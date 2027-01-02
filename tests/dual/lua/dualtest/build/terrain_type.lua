local K = setmetatable({}, {__index = function(_, k) return import('/lua/dualtest/build/kit.lua')[k] end})

DT.Blueprint('dtbt_tank', {chassis = 'land', weapons = {}})
DT.Blueprint('dtbt_wide', {chassis = 'land', weapons = {}, set = {Footprint = {SizeX = 2, SizeZ = 2}}})
DT.Blueprint('dtbt_hear', {chassis = 'land', weapons = {},
    set = {ScriptModule = '/lua/dualtest/build/units.lua', ScriptClass = 'TerrainHear'}})

local C = 'test_terrain_type.cpp: '
local W = 8

local function code(x, z)
    return GetTerrainType(x + 0.5, z + 0.5).TypeCode
end

local function edge(S)
    local x0, z0 = math.floor(S.ox) - 30, math.floor(S.oz) - 24
    local rows = {}
    for dz = 0, 52 do
        local row = {}
        for dx = 0, 90 do
            row[dx] = code(x0 + dx, z0 + dz)
        end
        rows[dz] = row
    end
    for dz = 2, 50 do
        for dx = W, 90 - W do
            local a, b = rows[dz][dx - 1], rows[dz][dx]
            local even = a ~= b
            for r = dz - 2, dz + 1 do
                for k = 1, W do
                    if rows[r][dx - k] ~= a or rows[r][dx + k - 1] ~= b then
                        even = false
                    end
                end
            end
            if even then
                S.edge = {x = x0 + dx, z = z0 + dz, a = a, b = b}
                LOG(string.format('OSCDT PROBE %s edge %d,%d %d|%d', S.name, S.edge.x, S.edge.z, a, b))
                return true
            end
        end
    end
    error('no terrain type edge on the site')
end

local function sides(S, text)
    return (string.gsub(text, '(%d+)', function(n)
        n = tonumber(n)
        if n == S.edge.a then
            return 'a'
        elseif n == S.edge.b then
            return 'b'
        end
        return n
    end))
end

local function listen(S, label)
    S.tt = ''
    local u = S.units[label]
    local was = u.OnTerrainTypeChange
    u.OnTerrainTypeChange = function(self, new, old)
        S.tt = S.tt .. new.TypeCode .. '<' .. tostring(old and old.TypeCode) .. ' '
        return was(self, new, old)
    end
end

local function heard(S)
    return sides(S, S.tt)
end

local function at(S, x, z)
    return x - S.ox, z - S.oz
end

local function place(label, bp, dx, dz)
    return {'run', function(S)
        edge(S)
        local x, z = at(S, S.edge.x + dx, S.edge.z + dz)
        S:spawn({label, bp, 1, x, z})
        listen(S, label)
    end}
end

local function warp(label, dx, dz)
    return {'run', function(S)
        local x, z = at(S, S.edge.x + dx, S.edge.z + dz)
        Warp(S.units[label], S:at(x, z))
    end}
end

local function move(label, dx, dz)
    return {'run', function(S)
        local x, z = at(S, S.edge.x + dx, S.edge.z + dz)
        IssueMove({S.units[label]}, S:at(x, z))
    end}
end

local function corner_on_b(S)
    local p = S.units.u:GetPosition()
    return math.floor(p[1] - 0.5 + 0.5) >= S.edge.x
end

DT.Scene({name = 'btt1-drives-onto-new-ground', budget = 120,
    case = C .. 'A unit\'s script hears its terrain type change as it drives onto new ground',
    steps = {
        place('u', 'dtbt_tank', -5.5, 0.5),
        {'wait', 10},
        {'check', 'still', heard, {eq = ''}},
        move('u', 5.5, 0.5),
        {'till', function(S) return S:qlen('u') == 0 end, 100, as = 'arrives'},
        {'check', 'heard', heard, {eq = 'b<a '}},
    }})

DT.Scene({name = 'btt2-killed-onto-new-ground', budget = 120,
    case = C .. 'A unit killed as it drives onto new ground still hears its terrain type change',
    steps = {
        place('u', 'dtbt_tank', -2.5, 0.5),
        move('u', 6.5, 0.5),
        {'till', corner_on_b, 60, as = 'crosses'},
        {'check', 'before', heard, {eq = ''}},
        {'kill', 'u'},
        {'wait', 1},
        {'check', 'heard', heard, {eq = 'b<a '}},
    }})

DT.Scene({name = 'btt3-warp-lands', budget = 20,
    case = C .. 'A Warp looks at the terrain type where the unit lands',
    steps = {
        place('u', 'dtbt_tank', 4.5, 0.5),
        {'wait', 2},
        {'check', 'made', heard, {eq = ''}},
        warp('u', -3.5, 0.5),
        {'check', 'heard', heard, {eq = 'a<b '}},
    }})

DT.Scene({name = 'btt4-footprint-corner', budget = 20,
    case = C .. 'A unit\'s terrain type is the cell at its footprint\'s corner',
    steps = {
        place('u', 'dtbt_wide', -5, 1.2),
        {'wait', 2},
        {'check', 'made', heard, {eq = ''}},
        warp('u', 0.4, 1.2),
        {'check', 'corner.63.4', heard, {eq = ''}},
        warp('u', 0.6, 1.2),
        {'check', 'corner.63.6', heard, {eq = 'b<a '}},
        {'run', function(S)
            local p = S.units.u:GetPosition()
            Warp(S.units.u, {-5, p[2], p[3]})
        end},
        {'check', 'off.map', function(S)
            return heard(S) .. GetTerrainType(-6, S.edge.z + 0.5).Name
        end, {eq = 'b<a 1<b Default'}},
    }})

DT.Scene({name = 'btt5-made-after-precreate', budget = 20,
    case = C .. 'A unit\'s script hears the terrain type it is made on, after OnPreCreate',
    steps = {
        {'run', function(S)
            edge(S)
            local x, z = at(S, S.edge.x + 4.5, S.edge.z + 0.5)
            S:spawn({'u', 'dtbt_hear', 1, x, z})
        end},
        {'check', 'told', function(S) return sides(S, S.units.u.DTTold) end,
            {eq = 'pre, Land<None Land, b<nil, create'}},
    }})

DT.Scene({name = 'btt6-layer-made', budget = 20,
    case = C .. 'A unit\'s script hears its starting layer as it is made, after OnPreCreate',
    steps = {
        {'run', function(S)
            edge(S)
            local x, z = at(S, S.edge.x + 4.5, S.edge.z + 0.5)
            S:spawn({'u', 'dtbt_hear', 1, x, z})
        end},
        {'check', 'told', function(S) return sides(S, S.units.u.DTTold) end,
            {eq = 'pre, Land<None Land, b<nil, create'}},
    }})

DT.Scene({name = 'btt6-layer-being-built', budget = 60,
    case = C .. 'A unit\'s script hears its starting layer as it is made, after OnPreCreate',
    units = {{'f', 'ueb0101', 1, 0, 0}},
    steps = {
        {'run', function(S)
            IssueBuildFactory({S.units.f}, 'dtbt_hear', 1)
        end},
        {'till', function(S) return K.frame_of(S, 'f', 'u') end, 30, as = 'made'},
        {'check', 'told', function(S)
            return (string.gsub(S.units.u.DTTold or '', '%d+<nil', 'T<nil'))
        end, {eq = 'pre, Land<None Land, T<nil, create'}},
        {'check', 'being.built', function(S) return K.built(S, 'u') end, {eq = 'unfinished'}},
    }})
