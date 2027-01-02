local K = setmetatable({}, {__index = function(_, k) return import('/lua/dualtest/build/kit.lua')[k] end})

local function sweep(S)
    K.sweep(S)
end

DT.Blueprint('dtbrs_factory', {base = 'ueb0101',
    set = {ScriptModule = '/lua/dualtest/build/units.lua', ScriptClass = 'KeepFrameFactory'}})

local C = 'test_rebuild_structure.cpp: '

local function guarding(label)
    return function(S) return S:qlen(label) == 1 and S:state(label, 'Guarding') end
end

DT.Scene({name = 'brs2-script-guard-rebuilds-nothing', budget = 240, after = sweep,
    case = C .. 'A script\'s Guard rebuilds nothing',
    units = {{'c', 'uel0301', 1, 0, 0}, {'p', 'ueb1101', 1, 20, 0}},
    steps = {
        {'run', function(S) IssueGuard({S.units.c}, S.units.p) end},
        {'wait', 2},
        {'kill', 'p'},
        {'wait', 200},
        {'check', 'rebuilt', function(S) return K.count(S, 20, 0, 1, 'ueb1101') end, {eq = 0}},
        {'check', 'guards', guarding('c'), {eq = true}},
    }})

for _, each in {'dies', 'taken-out'} do
    local how = each
    DT.Scene({name = 'brs10-factory-builds-on-' .. how, budget = 600, after = sweep,
        case = C .. 'A factory builds on the unit it took from a factory it guards as that one dies or is taken out of the game, and its guard ends after',
        units = {{'ward', 'dtbrs_factory', 1, -10, 0}, {'helper', 'dtbrs_factory', 1, 10, 0}},
        steps = {
            {'run', function(S)
                K.fill(S)
                IssueBuildFactory({S.units.ward}, 'uel0201', 3)
                IssueFactoryAssist({S.units.helper}, S.units.ward)
            end},
            {'till', function(S) return K.frame_of(S, 'helper', 'unit') end, 40, as = 'takes'},
            {'check', 'unfinished', function(S) return K.built(S, 'unit') end, {eq = 'unfinished'}},
            {'run', function(S)
                if how == 'dies' then
                    S.units.ward:Kill()
                else
                    S.units.ward:Destroy()
                end
            end},
            {'wait', 1},
            {'check', 'guards', guarding('helper'), {eq = true}},
            {'check', 'focus', function(S) return K.focus(S, 'helper') end, {eq = 'unit'}},
            {'till', function(S) return K.built(S, 'unit') == 'done' end, 340, as = 'built'},
            {'till', function(S) return S:qlen('helper') == 0 end, 200, as = 'guard.ends'},
        }})
end

