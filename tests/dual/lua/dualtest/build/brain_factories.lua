local K = setmetatable({}, {__index = function(_, k) return import('/lua/dualtest/build/kit.lua')[k] end})

local function sweep(S)
    K.sweep(S)
end

DT.Blueprint('dtbf_gate', {base = 'ueb0101', set = {Economy = {BuildableCategory = {}}}})

local C = 'test_brain_factories.cpp: '

local function tags(S, list)
    if list == nil then
        return 'nil'
    end
    if type(list) ~= 'table' then
        return tostring(list)
    end
    local s = ''
    for _, u in list do
        s = s .. S:label_of(u) .. ' '
    end
    return s
end

local function raises(f)
    local ok, msg = pcall(f)
    if ok then
        return 'no error'
    end
    return tostring(msg)
end

local function eval(name, f, expect)
    return {'check', name, f, expect}
end

local function list(S, labels)
    local t = {}
    for _, l in labels do
        table.insert(t, S.units[l])
    end
    return t
end

local FAC1, FAC2, TANK1, TANK2 = 'ueb0101', 'ueb0201', 'uel0201', 'uel0202'
local TEMPLATE = {'Name', 'Plan', {TANK1, 1, 1, 'attack', 'None'}}

DT.Scene({name = 'bbf1-canbuild-restriction', budget = 10, after = sweep,
    case = C .. 'A unit\'s CanBuild leaves out what its own restriction holds',
    units = {{'held', FAC1, 1, 0, 0}, {'free', FAC1, 1, 20, 0}},
    steps = {
        eval('before', function(S) return S.units.held:CanBuild(TANK1) end, {eq = true}),
        {'run', function(S) S.units.held:AddBuildRestriction(categories.TECH1) end},
        eval('held', function(S) return S.units.held:CanBuild(TANK1) end, {eq = false}),
        eval('held.upgrade', function(S) return S.units.held:CanBuild(FAC2) end, {eq = true}),
        eval('free.any.case', function(S) return S.units.free:CanBuild('UEL0201') end, {eq = true}),
        eval('free.tech2', function(S) return S.units.free:CanBuild(TANK2) end, {eq = false}),
    }})

DT.Scene({name = 'bbf2-canbuild-raises', budget = 10, after = sweep,
    case = C .. 'A unit\'s CanBuild raises for an unknown blueprint and for wrong arguments',
    units = {{'fac', FAC1, 1, 0, 0}},
    steps = {
        eval('unknown', function(S) return raises(function() return S.units.fac:CanBuild('nosuch') end) end,
            {match = 'Unknown unit blueprint id: nosuch'}),
        eval('table', function(S) return raises(function() return S.units.fac:CanBuild({}) end) end,
            {match = 'attempt to use as string a table value'}),
        eval('none', function(S) return raises(function() return S.units.fac:CanBuild() end) end,
            {match = 'expected 2 args, but got 1'}),
        eval('two', function(S) return raises(function() return S.units.fac:CanBuild(TANK1, 1) end) end,
            {match = 'expected 2 args, but got 3'}),
    }})

DT.Scene({name = 'bbf3-canbuildplatoon-picks', budget = 10, after = sweep,
    case = C .. 'CanBuildPlatoon picks from the army\'s static factories without a list, else from the list',
    units = {{'boat', 'uel0401', 1, -30, 0}, {'a', FAC1, 1, 0, 0}, {'b', FAC1, 1, 20, 0}},
    steps = {
        eval('army', function(S) return tags(S, S.brain:CanBuildPlatoon(TEMPLATE)) end, {eq = 'a '}),
        eval('list', function(S) return tags(S, S.brain:CanBuildPlatoon(TEMPLATE, list(S, {'b', 'a'}))) end,
            {eq = 'b '}),
        eval('mobile', function(S) return tags(S, S.brain:CanBuildPlatoon(TEMPLATE, list(S, {'boat'}))) end,
            {eq = 'boat '}),
        eval('any.case', function(S)
            return tags(S, S.brain:CanBuildPlatoon({'Name', 'Plan', {'UEL0201', 1, 1}}, list(S, {'a'})))
        end, {eq = 'a '}),
        eval('no.rows', function(S) return tags(S, S.brain:CanBuildPlatoon({'Name', 'Plan'}, list(S, {'a'}))) end,
            {eq = ''}),
    }})

for _, each in {'busy', 'upgrading', 'being-built', 'dead', 'destroyed', 'destroyed-gone', 'restricted',
                'does-not-build'} do
    local why = each
    local units = {{'good', FAC1, 1, 20, 0}}
    if why == 'does-not-build' then
        table.insert(units, {'bad', 'ueb0102', 1, 0, 0})
    elseif why == 'being-built' then
        table.insert(units, {'e', 'uel0105', 1, 0, 8})
    else
        table.insert(units, {'bad', FAC1, 1, 0, 0})
    end
    local steps = {}
    if why == 'being-built' then
        table.insert(steps, {'run', function(S)
            K.fill(S)
            IssueBuildMobile({S.units.e}, S:at(0, 0), FAC1, {})
        end})
        table.insert(steps, {'till', function(S) return K.frame_of(S, 'e', 'bad') end, 30, as = 'frame'})
    else
        table.insert(steps, eval('takes', function(S)
            return tags(S, S.brain:CanBuildPlatoon(TEMPLATE, list(S, {'bad'})))
        end, why == 'does-not-build' and {eq = 'nil'} or {eq = 'bad '}))
        table.insert(steps, {'run', function(S)
            local bad = S.units.bad
            if why == 'busy' then
                IssueBuildFactory({bad}, TANK1, 1)
            elseif why == 'upgrading' then
                IssueUpgrade({bad}, FAC2)
            elseif why == 'dead' then
                bad:Kill()
            elseif why == 'restricted' then
                bad:AddBuildRestriction(categories.TECH1)
            elseif why == 'destroyed' or why == 'destroyed-gone' then
                S.bad = bad
                bad:Destroy()
            end
        end})
        if why == 'destroyed-gone' then
            table.insert(steps, {'wait', 2})
        end
    end
    table.insert(steps, eval('passes.over', function(S)
        local bad = S.bad or S.units.bad
        return tags(S, S.brain:CanBuildPlatoon(TEMPLATE, {bad, S.units.good}))
    end, {eq = 'good '}))
    table.insert(steps, eval('alone', function(S)
        return tags(S, S.brain:CanBuildPlatoon(TEMPLATE, {S.bad or S.units.bad}))
    end, {eq = 'nil'}))
    DT.Scene({name = 'bbf4-passes-over-' .. why, budget = 40, after = sweep,
        case = C .. 'CanBuildPlatoon passes over a factory that can\'t take the build now',
        units = units,
        steps = steps})
end

DT.Scene({name = 'bbf5-first-order-not-a-build', budget = 10, after = sweep,
    case = C .. 'CanBuildPlatoon takes a factory whose first order isn\'t a build',
    units = {{'a', FAC1, 1, 0, 0}, {'b', FAC1, 1, 20, 0}},
    steps = {
        {'run', function(S)
            IssueFactoryAssist({S.units.a}, S.units.b)
            IssueBuildFactory({S.units.a}, TANK1, 1)
        end},
        eval('queue', function(S) return S:qlen('a') end, {eq = 2}),
        eval('takes', function(S) return tags(S, S.brain:CanBuildPlatoon({{TANK1, 1, 1}}, list(S, {'a', 'b'}))) end,
            {eq = 'a '}),
    }})

DT.Scene({name = 'bbf6-nil-restriction-or-no-units', budget = 10,
    after = function(S)
        RemoveBuildRestriction(S.armies[1], categories.TECH1)
        sweep(S)
    end,
    case = C .. 'CanBuildPlatoon gives nil for an army restriction and for a list with no units',
    units = {{'a', FAC1, 1, 0, 0}},
    steps = {
        eval('empty', function(S) return tags(S, S.brain:CanBuildPlatoon({{TANK1, 1, 1}}, {})) end, {eq = 'nil'}),
        eval('no.units', function(S)
            return tags(S, S.brain:CanBuildPlatoon({{TANK1, 1, 1}}, {{}, 5, 'a', S.brain}))
        end, {eq = 'nil'}),
        eval('one.unit', function(S) return tags(S, S.brain:CanBuildPlatoon({{TANK1, 1, 1}}, {{}, S.units.a})) end,
            {eq = 'a '}),
        {'run', function(S) AddBuildRestriction(S.armies[1], categories.TECH1) end},
        eval('restricted', function(S) return tags(S, S.brain:CanBuildPlatoon({{TANK1, 1, 1}}, list(S, {'a'}))) end,
            {eq = 'nil'}),
    }})

DT.Scene({name = 'bbf7-factory-of-each-row', budget = 10, after = sweep,
    case = C .. 'CanBuildPlatoon gives the factory of each row, in the rows\' order',
    units = {{'a', FAC1, 1, 0, 0}, {'b', FAC2, 1, 20, 0}},
    steps = {
        eval('two', function(S)
            return tags(S, S.brain:CanBuildPlatoon({'N', '', {TANK2, 1, 1}, {TANK1, 1, 1}}, list(S, {'a', 'b'})))
        end, {eq = 'b a '}),
        eval('same', function(S)
            return tags(S, S.brain:CanBuildPlatoon({'N', '', {TANK1, 1, 1}, {TANK1, 1, 2}}, list(S, {'a'})))
        end, {eq = 'a a '}),
        eval('one.missing', function(S)
            return tags(S, S.brain:CanBuildPlatoon({'N', '', {TANK1, 1, 1}, {TANK2, 1, 1}}, list(S, {'a'})))
        end, {eq = 'nil'}),
        eval('unknown', function(S)
            return tags(S, S.brain:CanBuildPlatoon({'N', '', {'nosuch', 1, 1}, {TANK1, 1, 1}}, list(S, {'a'})))
        end, {eq = 'nil'}),
    }})

DT.Scene({name = 'bbf8-canbuildplatoon-arguments', budget = 10, after = sweep,
    case = C .. 'CanBuildPlatoon\'s wrong arguments',
    units = {{'a', FAC1, 1, 0, 0}},
    steps = {
        eval('name', function(S) return tags(S, S.brain:CanBuildPlatoon('Name', list(S, {'a'}))) end, {eq = 'nil'}),
        eval('string.list', function(S)
            return raises(function() return S.brain:CanBuildPlatoon({{TANK1, 1, 1}}, 'a') end)
        end, {match = 'Suggested factory list is not a table!'}),
        eval('nil.list', function(S)
            return raises(function() return S.brain:CanBuildPlatoon({{TANK1, 1, 1}}, nil) end)
        end, {match = 'Suggested factory list is not a table!'}),
        eval('none', function(S) return raises(function() return S.brain:CanBuildPlatoon() end) end,
            {match = 'expected between 2 and 3 args, but got 1'}),
        eval('three', function(S)
            return raises(function() return S.brain:CanBuildPlatoon({}, list(S, {'a'}), 1) end)
        end, {match = 'expected between 2 and 3 args, but got 4'}),
    }})

DT.Scene({name = 'bbf9-available-factories', budget = 60, after = sweep,
    case = C .. 'GetAvailableFactories lists the static factories that build and aren\'t busy',
    units = {{'boat', 'uel0401', 1, -30, 0}, {'shell', 'dtbf_gate', 1, -12, 0}, {'a', FAC1, 1, 0, 0},
             {'b', FAC1, 1, 12, 0}, {'e', 'uel0105', 1, 24, 8}},
    steps = {
        {'run', function(S)
            K.fill(S)
            IssueBuildMobile({S.units.e}, S:at(24, 0), FAC1, {})
        end},
        {'till', function(S) return K.frame_of(S, 'e', 'c') end, 30, as = 'frame'},
        eval('all', function(S) return tags(S, S.brain:GetAvailableFactories()) end, {eq = 'a b '}),
        {'run', function(S)
            IssueFactoryAssist({S.units.a}, S.units.b)
            IssueBuildFactory({S.units.b}, TANK1, 1)
        end},
        eval('assisting', function(S) return S:qlen('a') end, {eq = 1}),
        eval('busy', function(S) return tags(S, S.brain:GetAvailableFactories()) end, {eq = 'a '}),
        {'kill', 'a'},
        eval('dead', function(S) return tags(S, S.brain:GetAvailableFactories()) end, {eq = ''}),
    }})

DT.Scene({name = 'bbf10-available-factories-radius', budget = 10, after = sweep,
    case = C .. 'GetAvailableFactories keeps to a radius above 0, given with its point',
    units = {{'a', FAC1, 1, 0, 0}, {'b', FAC1, 1, 3, 4}, {'c', FAC1, 1, 40, 0}},
    steps = {
        eval('r5', function(S) return tags(S, S.brain:GetAvailableFactories(S:at(0, 0), 5)) end, {eq = 'a b '}),
        eval('r4.99', function(S)
            local p = S:at(0, 0)
            return tags(S, S.brain:GetAvailableFactories({p[1], p[2] + 80, p[3]}, 4.99))
        end, {eq = 'a '}),
        eval('r0', function(S) return tags(S, S.brain:GetAvailableFactories(S:at(0, 0), 0)) end, {eq = 'a b c '}),
        eval('r-3', function(S) return tags(S, S.brain:GetAvailableFactories(S:at(0, 0), -3)) end, {eq = 'a b c '}),
        eval('none', function(S) return tags(S, S.brain:GetAvailableFactories(S:at(0, 0))) end, {eq = 'a b c '}),
    }})

DT.Scene({name = 'bbf11-available-factories-arguments', budget = 10, after = sweep,
    case = C .. 'GetAvailableFactories\' wrong arguments',
    steps = {
        eval('string.radius', function(S)
            return raises(function() return S.brain:GetAvailableFactories({1, 1, 1}, '5') end)
        end, {match = 'attempt to use as number a string value'}),
        eval('nil.point', function(S) return raises(function() return S.brain:GetAvailableFactories(nil, 5) end) end,
            {match = 'attempt to index a nil value'}),
        eval('short.point', function(S)
            return raises(function() return S.brain:GetAvailableFactories({1, 1}, 5) end)
        end, {match = 'attempt to get as number a nil value'}),
        eval('three', function(S)
            return raises(function() return S.brain:GetAvailableFactories({1, 1, 1}, 5, 1) end)
        end, {match = 'expected between 1 and 3 args, but got 4'}),
    }})

DT.Scene({name = 'bbf12-decide-what-to-build', budget = 10,
    after = sweep,
    case = C .. 'DecideWhatToBuild gives the type\'s first blueprint its builder can build',
    units = {{'eng', 'uel0105', 1, 0, 0}},
    steps = {
        eval('type.any.case', function(S)
            return tostring(S.brain:DecideWhatToBuild(S.units.eng, 't1RESOURCE', {{'T1Resource', 'ueb1103'}}))
        end, {eq = 'ueb1103'}),
        eval('cannot', function(S)
            return tostring(S.brain:DecideWhatToBuild(S.units.eng, 'T1Resource', {{'T1Resource', 'ueb1202'}}))
        end, {eq = 'nil'}),
        eval('first.buildable', function(S)
            return tostring(S.brain:DecideWhatToBuild(S.units.eng, 'A', {{'A', 'ueb1202', 'nosuch', 'UEB1103'}}))
        end, {eq = 'UEB1103'}),
        eval('first.row', function(S)
            return tostring(S.brain:DecideWhatToBuild(S.units.eng, 'A',
                {{'B', 'ueb1103'}, {'A', 'ueb1202'}, {'A', 'ueb1103'}}))
        end, {eq = 'ueb1103'}),
        eval('no.type', function(S)
            return tostring(S.brain:DecideWhatToBuild(S.units.eng, 'A', {{'B', 'ueb1103'}}))
        end, {eq = 'nil'}),
        eval('not.a.table', function(S)
            return tostring(S.brain:DecideWhatToBuild(S.units.eng, 'A', 'ueb1103'))
        end, {eq = 'nil'}),
        {'run', function(S) S.units.eng:AddBuildRestriction(categories.ueb1103) end},
        eval('restricted', function(S)
            return tostring(S.brain:DecideWhatToBuild(S.units.eng, 'A', {{'A', 'ueb1103'}}))
        end, {eq = 'nil'}),
    }})

DT.Scene({name = 'bbf13-decide-what-to-build-arguments', budget = 10, after = sweep,
    case = C .. 'DecideWhatToBuild\'s wrong arguments',
    units = {{'eng', 'uel0105', 1, 0, 0}},
    steps = {
        eval('two', function(S) return raises(function() return S.brain:DecideWhatToBuild(S.units.eng, 'A') end) end,
            {match = 'expected 4 args, but got 3'}),
        eval('four', function(S)
            return raises(function() return S.brain:DecideWhatToBuild(S.units.eng, 'A', {}, 1) end)
        end, {match = 'expected 4 args, but got 5'}),
        eval('table.type', function(S)
            return raises(function() return S.brain:DecideWhatToBuild(S.units.eng, {}, {}) end)
        end, {match = 'attempt to use as string a table value'}),
        eval('number.type', function(S)
            return raises(function() return S.brain:DecideWhatToBuild(S.units.eng, 'A', {{1, 'ueb1103'}}) end)
        end, {match = 'attempt to get as string a number value'}),
    }})

local function count(buildee, builder)
    return function(S)
        return S.brain:NumCurrentlyBuilding(categories[buildee], categories[builder])
    end
end

DT.Scene({name = 'bbf14-num-currently-building', budget = 80, after = sweep,
    case = C .. 'NumCurrentlyBuilding counts those who build or upgrade, not those who help',
    units = {{'eng', 'uel0105', 1, 0, 0}, {'helper', 'uel0105', 1, 4, 0}, {'fac', FAC1, 1, 30, 0}},
    steps = {
        {'run', function(S)
            K.fill(S)
            IssueBuildMobile({S.units.eng}, S:at(2, 4), 'ueb1101', {})
            IssueUpgrade({S.units.fac}, FAC2)
        end},
        {'till', function(S) return K.frame_of(S, 'eng', 'site') and K.frame_of(S, 'fac', 'up') end, 40,
            as = 'both.build'},
        eval('builds', count('ueb1101', 'ENGINEER'), {eq = 1}),
        {'run', function(S) IssueRepair({S.units.helper}, S.units.site) end},
        {'till', function(S) return K.focus(S, 'helper') == 'site' end, 40, as = 'helps'},
        eval('not.helpers', count('ueb1101', 'ENGINEER'), {eq = 1}),
        eval('other.buildee', count('ueb1105', 'ENGINEER'), {eq = 0}),
        eval('other.builder', count('ueb1101', 'FACTORY'), {eq = 0}),
        eval('upgrade', count(FAC2, 'FACTORY'), {eq = 1}),
        eval('all', count('STRUCTURE', 'ALLUNITS'), {eq = 2}),
        {'kill', 'eng'},
        eval('killed', count('ueb1101', 'ENGINEER'), {eq = 0}),
    }})

DT.Scene({name = 'bbf15-num-currently-building-arguments', budget = 10, after = sweep,
    case = C .. 'NumCurrentlyBuilding takes two categories',
    steps = {
        eval('one', function(S) return raises(function() return S.brain:NumCurrentlyBuilding(categories.TECH1) end) end,
            {match = 'expected 3 args, but got 2'}),
        eval('three', function(S)
            return raises(function()
                return S.brain:NumCurrentlyBuilding(categories.TECH1, categories.TECH1, 1)
            end)
        end, {match = 'expected 3 args, but got 4'}),
    }})

DT.Scene({name = 'bbf16-buildunit-orders', budget = 10, after = sweep,
    case = C .. 'BuildUnit orders as many of a known blueprint as asked',
    units = {{'a', FAC1, 1, 0, 0}},
    steps = {
        eval('returns', function(S) return S.brain:BuildUnit(S.units.a, TANK1, 1) end, {eq = 1}),
        eval('one', function(S) return S:qlen('a') end, {eq = 1}),
        {'run', function(S) S.brain:BuildUnit(S.units.a, 'UEL0202', 3) end},
        eval('three.more', function(S) return S:qlen('a') end, {eq = 4}),
        {'run', function(S)
            S.brain:BuildUnit(S.units.a, TANK1, 0)
            S.brain:BuildUnit(S.units.a, 'nosuch', 1)
            S.brain:BuildUnit(S.units.a, nil, 1)
        end},
        eval('none.more', function(S) return S:qlen('a') end, {eq = 4}),
    }})

DT.Scene({name = 'bbf17-buildunit-takers', budget = 40, after = sweep,
    case = C .. 'BuildUnit\'s orders go only to a unit that takes IssueBuildFactory\'s',
    units = {{'a', FAC1, 1, 0, 0}, {'shell', 'dtbf_gate', 1, 12, 0}, {'tank', TANK1, 1, 24, 0},
             {'dead', FAC1, 1, -12, 0}, {'f', FAC1, 1, -26, 0}},
    steps = {
        {'run', function(S)
            K.fill(S)
            IssueBuildFactory({S.units.f}, 'uel0105', 1)
        end},
        {'till', function(S) return K.frame_of(S, 'f', 'site') end, 30, as = 'frame'},
        {'kill', 'dead'},
        {'run', function(S)
            for _, label in {'a', 'shell', 'tank', 'site', 'dead'} do
                S.brain:BuildUnit(S.units[label], TANK1, 1)
            end
        end},
        eval('orders', function(S)
            local out = {}
            for _, label in {'a', 'shell', 'tank', 'site', 'dead'} do
                table.insert(out, label .. '=' .. S:qlen(label))
            end
            return table.concat(out, ' ')
        end, {eq = 'a=1 shell=0 tank=0 site=0 dead=0'}),
    }})

DT.Scene({name = 'bbf18-buildunit-arguments', budget = 10, after = sweep,
    case = C .. 'BuildUnit\'s wrong arguments',
    units = {{'a', FAC1, 1, 0, 0}},
    steps = {
        eval('two', function(S) return raises(function() return S.brain:BuildUnit(S.units.a, TANK1) end) end,
            {match = 'expected 4 args, but got 3'}),
        eval('string.count', function(S)
            return raises(function() return S.brain:BuildUnit(S.units.a, TANK1, 'x') end)
        end, {match = 'attempt to get as int a string value'}),
        eval('queue', function(S) return S:qlen('a') end, {eq = 0}),
    }})

DT.Scene({name = 'bbf19-buildplatoon-multiplier', budget = 10, after = sweep,
    case = C .. 'BuildPlatoon orders each row\'s third value times the multiplier, rounded down',
    units = {{'a', FAC1, 1, 0, 0}, {'b', FAC1, 1, 12, 0}, {'c', FAC1, 1, 24, 0}},
    steps = {
        {'run', function(S)
            S.brain:BuildPlatoon({'N', '', {TANK1, -1, 6, 'attack', 'None'}}, list(S, {'a'}), 1)
            S.brain:BuildPlatoon({'N', '', {TANK1, 1, 1}, {TANK2, 1, 3}}, list(S, {'b'}), 1.5)
            S.brain:BuildPlatoon({'N', '', {TANK1, 1, 1}}, list(S, {'c'}), 0.5)
        end},
        eval('orders', function(S) return S:qlen('a') .. ' ' .. S:qlen('b') .. ' ' .. S:qlen('c') end,
            {eq = '6 5 0'}),
    }})

local ROWS = {'N', '', {TANK1, 1, 1}, {TANK2, 1, 1}, {TANK1, 1, 2}}

for _, each in {'over-two', 'over-one', 'no-unit-entry', 'destroyed-builder', 'rows-from-first'} do
    local how = each
    local steps = {}
    if how == 'destroyed-builder' then
        table.insert(steps, {'run', function(S)
            S.lost = S.units.a
            S.units.a:Destroy()
        end})
        table.insert(steps, {'wait', 2})
    end
    table.insert(steps, {'run', function(S)
        if how == 'over-two' then
            S.brain:BuildPlatoon(ROWS, list(S, {'a', 'b'}), 1)
        elseif how == 'over-one' then
            S.brain:BuildPlatoon(ROWS, list(S, {'a'}), 1)
        elseif how == 'no-unit-entry' then
            S.brain:BuildPlatoon(ROWS, {{}, S.units.b}, 1)
        elseif how == 'destroyed-builder' then
            S.brain:BuildPlatoon(ROWS, {S.lost, S.units.b}, 1)
        else
            S.brain:BuildPlatoon({{TANK1, 1, 1}, {TANK2, 1, 1}}, list(S, {'a', 'b'}), 1)
        end
    end})
    local expect = {['over-two'] = 'a=3 b=1', ['over-one'] = 'a=4 b=0', ['no-unit-entry'] = 'a=0 b=1',
        ['destroyed-builder'] = 'a=-1 b=1', ['rows-from-first'] = 'a=1 b=1'}
    table.insert(steps, eval('orders', function(S) return 'a=' .. S:qlen('a') .. ' b=' .. S:qlen('b') end,
        {eq = expect[how]}))
    DT.Scene({name = 'bbf20-buildplatoon-builders-' .. how, budget = 10, after = sweep,
        case = C .. 'BuildPlatoon takes a builder for each row, and starts over after the last',
        units = {{'a', FAC1, 1, 0, 0}, {'b', FAC1, 1, 12, 0}},
        steps = steps})
end

DT.Scene({name = 'bbf21-buildplatoon-arguments', budget = 10, after = sweep,
    case = C .. 'BuildPlatoon\'s wrong arguments',
    units = {{'a', FAC1, 1, 0, 0}},
    steps = {
        eval('two', function(S)
            return raises(function() return S.brain:BuildPlatoon({{TANK1, 1, 1}}, list(S, {'a'})) end)
        end, {match = 'expected 4 args, but got 3'}),
        eval('short.row', function(S)
            return raises(function() return S.brain:BuildPlatoon({{TANK1, 1}}, list(S, {'a'}), 1) end)
        end, {match = 'attempt to get as int a nil value'}),
        eval('table.multiplier', function(S)
            return raises(function() return S.brain:BuildPlatoon({{TANK1, 1, 1}}, list(S, {'a'}), {}) end)
        end, {match = 'attempt to get as number a table value'}),
        eval('queue', function(S) return S:qlen('a') end, {eq = 0}),
    }})
