local C = 'test_seabed_layer.cpp: '

local function on_bed(S)
    local p = S:u('a'):GetPosition()
    return p[2] - GetTerrainHeight(p[1], p[3])
end

DT.Scene({name = 'sl03-put-down-on-lake-bed',
    case = C .. 'A unit put down in a lake stands on its bed, on the seabed layer',
    site = 'water',
    units = {{'a', 'url0203', 1, 0, 0}},
    steps = {
        {'run', function(S)
            local p = S:u('a'):GetPosition()
            Warp(S:u('a'), {p[1], GetTerrainHeight(p[1], p[3]), p[3]})
        end},
        {'wait', 5},
        {'check', 'layer', function(S) return S:layer('a') end, {eq = 'Seabed'}},
        {'check', 'on_bed', on_bed, {near = 0, tol = 0.01}},
        {'move', 'a', -2, 0},
        {'wait', 5},
        {'check', 'layer', function(S) return S:layer('a') end, {eq = 'Seabed'}},
    },
    budget = 20})
