local K = setmetatable({}, {__index = function(_, k) return import('/lua/dualtest/build/kit.lua')[k] end})

local function sweep(S)
    K.sweep(S)
end

DT.Blueprint('dtbr_engineer', {base = 'uel0105',
    set = {Economy = {BuildableCategory = {'BUILTBYTIER1ENGINEER UEF', 'uel0105'}}}})

local C = 'test_build_restriction.cpp: '

local function build(label, bp, x, z)
    return {'run', function(S)
        IssueBuildMobile({S.units[label]}, S:at(x, z), bp, {})
    end}
end

local function failed(S)
    return K.told(S)
end

local function frames(bp, x, z)
    return function(S) return K.count(S, x, z, 1, bp) end
end

local function listen(S)
    K.hear(S, 'e', {'OnFailedToBuild'})
end

local function restrict(bp)
    return function(S)
        RemoveBuildRestriction(S.armies[1], categories[bp])
        K.sweep(S)
    end
end

for _, each in {true, false} do
    local on = each
    local x = on and -25 or -23
    DT.Scene({name = 'bbr1-extractor-' .. (on and 'on' or 'off'), budget = 60, after = sweep,
        case = C .. 'An extractor is built on its deposit, and off it the build fails at once',
        units = {{'e', 'uel0105', 1, -25, 16}},
        steps = {
            {'run', function(S)
                local p = S:at(-25, 20)
                CreateResourceDeposit('Mass', p[1], p[2], p[3], 1)
                listen(S)
            end},
            build('e', 'ueb1103', x, 20),
            {'wait', 1},
            {'check', 'ordered', function(S) return S:qlen('e') end, on and {eq = 1} or {eq = 0}},
            {'check', 'failed', failed, on and {eq = ''} or {eq = 'e OnFailedToBuild; '}},
            {'wait', 40},
            {'check', 'frames', frames('ueb1103', x, 20), on and {eq = 1} or {eq = 0}},
            {'check', 'failed', failed, on and {eq = ''} or {eq = 'e OnFailedToBuild; '}},
        }})
end

for _, each in {'allowed', 'not-buildable', 'army-restricted', 'unit-restricted', 'script-refuses'} do
    local why = each
    local bp = why == 'not-buildable' and 'ueb1301' or 'ueb1101'
    DT.Scene({name = 'bbr2-dropped-' .. why, budget = 60, after = restrict('ueb1101'),
        case = C .. 'A build its builder may not make is dropped as it comes up, with no OnFailedToBuild',
        units = {{'e', 'uel0105', 1, 0, 0}},
        steps = {
            {'run', function(S)
                listen(S)
                if why == 'army-restricted' then
                    AddBuildRestriction(S.armies[1], categories.ueb1101)
                elseif why == 'unit-restricted' then
                    S.units.e:AddBuildRestriction(categories.ueb1101)
                elseif why == 'script-refuses' then
                    S.units.e.CheckBuildRestriction = function() return false end
                end
            end},
            build('e', bp, 4, 0),
            {'wait', 1},
            {'check', 'ordered', function(S) return S:qlen('e') end, why == 'allowed' and {eq = 1} or {eq = 0}},
            {'wait', 40},
            {'check', 'frames', frames(bp, 4, 0), why == 'allowed' and {eq = 1} or {eq = 0}},
            {'check', 'failed', failed, {eq = ''}},
        }})
end

DT.Scene({name = 'bbr3-army-restricted-under-way', budget = 60, after = restrict('ueb1101'),
    case = C .. 'A build its army may not make once its order is under way goes on',
    units = {{'e', 'uel0105', 1, 0, 0}},
    steps = {
        {'run', listen},
        build('e', 'ueb1101', 4, 0),
        {'wait', 1},
        {'check', 'ordered', function(S) return S:qlen('e') end, {eq = 1}},
        {'run', function(S) AddBuildRestriction(S.armies[1], categories.ueb1101) end},
        {'till', function(S) return K.frame_of(S, 'e', 'frame') end, 40, as = 'frame'},
        {'check', 'failed', failed, {eq = ''}},
    }})

for _, each in {true, false} do
    local refuses = each
    DT.Scene({name = 'bbr4-factory-build-' .. (refuses and 'refused' or 'taken'), budget = 60, after = sweep,
        case = C .. 'A factory build is dropped as it comes up where its unit\'s script refuses it, and the factory ordered with that unit builds',
        units = {{'f', 'ueb0101', 1, -12, 0}, {'e', 'dtbr_engineer', 1, 6, 0}},
        steps = {
            {'run', function(S)
                listen(S)
                S.units.e.CheckBuildRestriction = function() return not refuses end
                S.at_e = S:pos('e')
                IssueBuildFactory({S.units.e, S.units.f}, 'uel0105', 1)
            end},
            {'check', 'ordered', function(S) return S:qlen('e') end, {eq = 1}},
            {'wait', 1},
            {'check', 'ordered', function(S) return S:qlen('e') end, refuses and {eq = 0} or {eq = 1}},
            {'wait', 9},
            {'check', 'frame.factory', function(S) return S:label_of(S.units.f:GetFocusUnit()) end, {eq = 'other'}},
            {'check', 'frame.engineer', frames('uel0105', 6, 0), refuses and {eq = 0} or {eq = 1}},
            {'check', 'stays', function(S) return S:pos('e') == S.at_e end, {eq = true}},
            {'check', 'failed', failed, {eq = ''}},
        }})
end

for _, each in {'allowed', 'not-buildable', 'army-restricted', 'unit-restricted'} do
    local why = each
    local bp = why == 'not-buildable' and 'ueb1101' or 'uel0105'
    DT.Scene({name = 'bbr5-factory-' .. why, budget = 40,
        after = function(S)
            RemoveBuildRestriction(S.armies[1], categories.uel0105)
            K.sweep(S)
        end,
        case = C .. 'A factory build its factory may not make is dropped as its task prepares, with nothing built',
        units = {{'f', 'ueb0101', 1, 0, 0}},
        steps = {
            {'run', function(S)
                if why == 'army-restricted' then
                    AddBuildRestriction(S.armies[1], categories.uel0105)
                elseif why == 'unit-restricted' then
                    S.units.f:AddBuildRestriction(categories.uel0105)
                end
                pcall(IssueBuildFactory, {S.units.f}, bp, 1)
            end},
            {'wait', 10},
            {'check', 'frame', function(S) return S:label_of(S.units.f:GetFocusUnit()) end,
                why == 'allowed' and {eq = 'other'} or {eq = 'none'}},
            {'check', 'queue', function(S) return S:qlen('f') end, why == 'allowed' and {eq = 1} or {eq = 0}},
        }})
end
