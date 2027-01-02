local K = setmetatable({}, {__index = function(_, k) return import('/lua/dualtest/build/kit.lua')[k] end})

local function sweep(S)
    K.sweep(S)
end

local C = 'test_platoon_squads.cpp: '

DT.Scene({name = 'bps6-category-userdata', budget = 10, after = sweep,
    case = C .. 'Platoon category queries and template formation accept EntityCategory userdata',
    units = {{'m1', 'ueb1103', 1, 0, 0}, {'m2', 'ueb1103', 1, 40, 20}, {'f', 'ueb0101', 1, 2, 10}},
    steps = {
        {'run', function(S)
            S.pool = S.brain:GetPlatoonUniquelyNamed('ArmyPool')
            S.mex = categories.MASSEXTRACTION * categories.TECH1
            S.fac = categories.FACTORY * categories.LAND * categories.TECH1
            S.here = S:at(0, 0)
        end},
        {'check', 'userdata', function(S) return type(S.mex) end, {eq = 'userdata'}},
        {'check', 'count.mex', function(S) return S.pool:PlatoonCategoryCount(S.mex) end, {eq = 2}},
        {'check', 'count.fac', function(S) return S.pool:PlatoonCategoryCount(S.fac) end, {eq = 1}},
        {'check', 'around.10', function(S) return S.pool:PlatoonCategoryCountAroundPosition(S.mex, S.here, 10) end,
            {eq = 1}},
        {'check', 'around.100', function(S)
            return S.pool:PlatoonCategoryCountAroundPosition(S.mex, S.here, 100)
        end, {eq = 2}},
        {'run', function(S)
            S.mex_tmpl = {'T1MexUpgrade', 'UnitUpgradeAI', {S.mex, 1, 1, 'support', 'none'}}
            S.fac_tmpl = {'T1FacUpgrade', 'UnitUpgradeAI', {S.fac, 1, 1, 'support', 'none'}}
        end},
        {'check', 'can.mex', function(S) return S.pool:CanFormPlatoon(S.mex_tmpl, 1, S.here, 100) end, {eq = true}},
        {'check', 'can.fac', function(S) return S.pool:CanFormPlatoon(S.fac_tmpl, 1, S.here, 100) end, {eq = true}},
        {'check', 'form.mex', function(S)
            local p = S.pool:FormPlatoon(S.mex_tmpl, 1, S.here, 100)
            return p and table.getn(p:GetPlatoonUnits()) or 'nil'
        end, {eq = 1}},
        {'check', 'left.mex', function(S) return S.pool:PlatoonCategoryCount(S.mex) end, {eq = 1}},
        {'check', 'form.fac', function(S)
            local p = S.pool:FormPlatoon(S.fac_tmpl, 1, S.here, 100)
            return p and table.getn(p:GetPlatoonUnits()) or 'nil'
        end, {eq = 1}},
        {'check', 'left.fac', function(S) return S.pool:PlatoonCategoryCount(S.fac) end, {eq = 0}},
        {'check', 'cannot.fac', function(S) return S.pool:CanFormPlatoon(S.fac_tmpl, 1, S.here, 100) end,
            {eq = false}},
    }})
