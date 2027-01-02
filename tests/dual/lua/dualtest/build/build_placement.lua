local K = setmetatable({}, {__index = function(_, k) return import('/lua/dualtest/build/kit.lua')[k] end})

local function sweep(S)
    K.sweep(S)
end

local C = 'test_build_placement.cpp: '
local PGEN, FACTORY, MEX, SEAFACTORY = 'ueb1101', 'ueb0101', 'ueb1103', 'ueb0103'

local function can(bp, x, z)
    return function(S) return S.brain:CanBuildStructureAt(bp, S:at(x, z)) end
end

local function deposit(kind, x, z, size)
    return {'run', function(S)
        local p = S:at(x, z)
        CreateResourceDeposit(kind, p[1], p[2], p[3], size)
    end}
end

local function deep_water()
    local w, h = ScenarioInfo.size[1], ScenarioInfo.size[2]
    for x = 40, w - 40, 8 do
        for z = 40, h - 40, 8 do
            local deep = true
            for dx = -12, 12, 4 do
                for dz = -12, 12, 4 do
                    if GetSurfaceHeight(x + dx, z + dz) - GetTerrainHeight(x + dx, z + dz) < 4 then
                        deep = false
                    end
                end
            end
            if deep then
                return x + 0.5, z + 0.5
            end
        end
    end
end

DT.Scene({name = 'bbp1-layer-and-bounds', budget = 10, after = sweep,
    case = C .. 'placement: terrain layer and map bounds',
    steps = {
        {'check', 'land.on.land', can(PGEN, 0, 0), {eq = true}},
        {'run', function(S)
            local x, z = deep_water()
            S.sea = {x, GetSurfaceHeight(x, z), z}
        end},
        {'check', 'land.at.sea', function(S) return S.brain:CanBuildStructureAt(PGEN, S.sea) end, {eq = false}},
        {'check', 'naval.at.sea', function(S) return S.brain:CanBuildStructureAt(SEAFACTORY, S.sea) end,
            {eq = true}},
        {'check', 'naval.on.land', can(SEAFACTORY, 0, 0), {eq = false}},
        {'check', 'off.the.map', function(S)
            return S.brain:CanBuildStructureAt(FACTORY, {2, GetSurfaceHeight(2, S.oz), S.oz})
        end, {eq = false}},
    }})

DT.Scene({name = 'bbp2-structures-block', budget = 10, after = sweep,
    case = C .. 'placement: structures block, edge contact is allowed',
    units = {{'p', PGEN, 2, 0, 0}},
    steps = {
        {'check', 'same.place', can(PGEN, 0, 0), {eq = false}},
        {'check', 'overlap.half', can(PGEN, 1, 0), {eq = false}},
        {'check', 'shares.edge', can(PGEN, 2, 0), {eq = true}},
        {'check', 'factory.over', can(FACTORY, 4, 0), {eq = false}},
    }})

DT.Scene({name = 'bbp5-extractor-free-deposit', budget = 10, after = sweep,
    case = C .. 'placement: extractors need a free deposit',
    steps = {
        deposit('Mass', -34, -24, 1),
        {'check', 'on.deposit', can(MEX, -34, -24), {eq = true}},
        {'check', 'no.deposit', can(MEX, -14, -24), {eq = false}},
        {'check', 'pgen.anywhere', can(PGEN, -14, -24), {eq = true}},
        {'spawn', {'mex', MEX, 1, -34, -24}},
        {'check', 'taken', can(MEX, -34, -24), {eq = false}},
    }})

DT.Scene({name = 'bbp6-only-extractor-on-deposit', budget = 10, after = sweep,
    case = C .. 'placement: nothing but an extractor stands on a deposit, as in Moho',
    steps = {
        deposit('Mass', -30, -20, 1),
        deposit('Hydrocarbon', -20, 20, 3),
        {'check', 'on.it', can(PGEN, -30, -20), {eq = false}},
        {'check', 'skirt.over.margin', can(PGEN, -28.6, -20), {eq = false}},
        {'check', 'beside', can(PGEN, -28.5, -20), {eq = true}},
        {'check', 'hydro.margin', can(PGEN, -16.6, 20), {eq = false}},
        {'check', 'hydro.beside', can(PGEN, -16.5, 20), {eq = true}},
    }})

DT.Scene({name = 'bbp8-off-half-cell-deposit', budget = 10, after = sweep,
    case = C .. 'placement: an off-half-cell deposit rounds its refused ring with its extractor',
    steps = {
        deposit('Mass', 29.999, -24, 1),
        {'check', 'refused', can(PGEN, 31, -24), {eq = false}},
        {'check', 'before', can(PGEN, 27.5, -24), {eq = true}},
        {'check', 'after', can(PGEN, 32, -24), {eq = true}},
    }})

DT.Scene({name = 'bbp7-extractor-own-cell', budget = 10, after = sweep,
    case = C .. 'placement: an extractor goes on its deposit\'s own cell',
    steps = {
        deposit('Mass', -34, 24, 1),
        {'check', 'own.cell', can(MEX, -34, 24), {eq = true}},
        {'check', 'next.cell', can(MEX, -33, 24), {eq = false}},
        {'check', 'diagonal', can(MEX, -35, 23), {eq = false}},
    }})

