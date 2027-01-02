DT.Blueprint('dtbf_flier', {chassis = 'air', weapons = {}})

local function height(S, a)
    return S:u(a):GetPosition()[2]
end
local function above(S, a)
    local p = S:u(a):GetPosition()
    return p[2] - GetSurfaceHeight(p[1], p[3])
end
local function risen(a, h)
    return function(S) return S:layer(a) == 'Air' and above(S, a) > h end
end

local function listen_fall(S)
    local u = S:u('u')
    S.told = ''
    u.OnKilled = function(self)
    end
    local layer_was = u.OnLayerChange
    u.OnLayerChange = function(self, new, old)
        S.told = S.told .. 'layer ' .. new .. ' ' .. old .. ', '
        if layer_was then
            return layer_was(self, new, old)
        end
    end
    u.OnImpact = function(self, with)
        S.told = S.told .. 'impact ' .. with .. ', '
        S.impacted = true
    end
end

local function kill(S)
    S.heights = {}
    S:u('u'):Kill()
end

local function falls_till_down(S)
    if S:gone('u') then
        return true
    end
    table.insert(S.heights, height(S, 'u'))
    return S:layer('u') ~= 'Air'
end

local function second_difference(S)
    local h = S.heights
    return (h[4] - h[3]) - (h[3] - h[2])
end

local C = 'test_ballistic_fall.cpp: '

DT.Scene({name = 'bf04-falls-and-crashes', budget = 250,
    case = C .. 'A killed aircraft in flight falls by Moho\'s gravity and is Crashed on the ground',
    units = {{'u', 'dtbf_flier', 1, 0, 0}},
    steps = {
        {'till', risen('u', 8), 80, as = 'rises'},
        {'run', listen_fall},
        {'run', kill},
        {'wait', 1},
        {'check', 'layer.falling', function(S) return S:layer('u') end, {eq = 'Air'}},
        {'till', falls_till_down, 150, as = 'falls'},
        {'check', 'gravity', second_difference, {near = -0.049, tol = 1e-3}},
        {'check', 'layer', function(S) return S:layer('u') end, {eq = 'Land'}},
        {'check', 'on.ground', function(S) return above(S, 'u') end, {near = 0, tol = 1e-3}},
        {'check', 'told', function(S) return S.told end, {eq = 'layer Land Air, impact Terrain, '}},
        {'run', function(S) S.rest = S:pos('u') end},
        {'wait', 5},
        {'check', 'still', function(S) return S:pos('u') == S.rest end, {eq = true}},
        {'check', 'told.after', function(S) return S.told end, {eq = 'layer Land Air, impact Terrain, '}},
    }})

DT.Scene({name = 'bf06-crashes-on-water', site = 'water', budget = 250,
    case = C .. 'A killed aircraft falling over the sea is Crashed on the water\'s surface',
    units = {{'u', 'dtbf_flier', 1, 0, 0}},
    steps = {
        {'till', risen('u', 8), 80, as = 'rises'},
        {'run', listen_fall},
        {'run', kill},
        {'till', function(S) return S.impacted end, 150, as = 'falls'},
        {'wait', 1},
        {'check', 'layer', function(S) return S:layer('u') end, {eq = 'Water'}},
        {'check', 'on.water', function(S) return above(S, 'u') end, {near = 0, tol = 1e-3}},
        {'check', 'told', function(S) return S.told end, {eq = 'layer Water Air, impact Water, '}},
    }})

DT.Scene({name = 'bf09-stunned-stops', budget = 150,
    case = C .. 'A stunned aircraft killed in flight has its motion stop',
    units = {{'u', 'dtbf_flier', 1, -30, 0}},
    steps = {
        {'till', risen('u', 8), 80, as = 'rises'},
        {'move', 'u', 60, 0},
        {'wait', 15},
        {'check', 'flies', function(S) return S:speed('u') end, {gt = 5}},
        {'run', function(S)
            local u = S:u('u')
            local was = u.OnMotionHorzEventChange
            S.horz = ''
            u.OnMotionHorzEventChange = function(self, new, old)
                S.horz = S.horz .. new .. ' '
                if was then
                    return was(self, new, old)
                end
            end
            u.OnKilled = function(self)
            end
            u:SetStunned(0.5)
            u:Kill()
        end},
        {'wait', 1},
        {'check', 'horz', function(S) return S.horz end, {eq = 'Stopped '}},
    }})

DT.Scene({name = 'bf10-stunned-hangs', budget = 120,
    case = C .. 'A stunned aircraft killed in flight hangs until its stun runs out',
    units = {{'u', 'dtbf_flier', 1, 0, 0}},
    steps = {
        {'till', risen('u', 8), 80, as = 'rises'},
        {'run', function(S)
            local u = S:u('u')
            u.OnKilled = function(self)
            end
            u:SetStunned(0.5)
            u:Kill()
            S.y0 = height(S, 'u')
        end},
        {'watch', 'hangs', function(S) return height(S, 'u') == S.y0 end, 4, 'count', {eq = 4}},
        {'wait', 3},
        {'check', 'falls', function(S) return height(S, 'u') < S.y0 end, {eq = true}},
    }})
