local K = setmetatable({}, {__index = function(_, k) return import('/lua/dualtest/build/kit.lua')[k] end})

local function sweep(S)
    K.sweep(S)
end

DT.Blueprint('dtbp_tank', {chassis = 'land', weapons = {}})

local C = 'test_raised_platforms.cpp: '

local function above(label)
    return function(S)
        local p = S.units[label]:GetPosition()
        return p[2] - GetTerrainHeight(p[1], p[3])
    end
end

DT.Scene({name = 'brp1-tank-on-deck', budget = 10, after = sweep,
    case = C .. 'A land unit on a factory\'s deck stands on its raised platform',
    units = {{'f', 'ueb0101', 1, 0, 0}, {'u', 'dtbp_tank', 1, 0, 0.5}, {'away', 'dtbp_tank', 1, 0, 8}},
    steps = {
        {'wait', 1},
        {'check', 'on.deck', above('u'), {gt = 0.1}},
        {'check', 'away', above('away'), {near = 0, tol = 0.01}},
    }})

DT.Scene({name = 'brp2-drives-off-deck', budget = 60, after = sweep,
    case = C .. 'A unit driving off a deck rides it, and a dying factory\'s deck is gone',
    units = {{'f', 'ueb0101', 1, 0, 0}, {'u', 'dtbp_tank', 1, 0, 0}},
    steps = {
        {'wait', 1},
        {'run', function(S) S.deck = above('u')(S) end},
        {'move', 'u', 0, 16},
        {'till', function(S) local _, z = S:xz('u') return z > 0.2 end, 30, as = 'moves'},
        {'check', 'on.deck', function(S) local _, z = S:xz('u') return z end, {lt = 1.5}},
        {'check', 'rides', function(S) return above('u')(S) - S.deck end, {near = 0, tol = 0.01}},
        {'check', 'deck', function(S) return S.deck end, {gt = 0.1}},
        {'kill', 'f'},
        {'wait', 1},
        {'check', 'deck.gone', above('u'), {near = 0, tol = 0.01}},
    }})

DT.Scene({name = 'brp7-no-mobile-deck', budget = 10, after = sweep,
    case = C .. 'A unit stands on no mobile unit\'s deck',
    units = {{'rover', 'uel0401', 1, 0, 0}, {'u', 'dtbp_tank', 1, 0, 0.5}},
    steps = {
        {'wait', 1},
        {'check', 'on.ground', above('u'), {near = 0, tol = 0.01}},
    }})
