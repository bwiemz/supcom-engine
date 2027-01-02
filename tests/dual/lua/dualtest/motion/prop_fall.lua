local C = 'test_prop_fall.cpp: '
local pine = '/env/evergreen/props/trees/pine06_v1_prop.bp'
local big_pine = '/env/evergreen/props/trees/pine06_big_v1_prop.bp'

local function plant(label, bp, x, z)
    return {'run', function(S)
        S.props = S.props or {}
        local ax, az = S.ox + x, S.oz + z
        S.props[label] = CreatePropHPR(bp or pine, ax, GetTerrainHeight(ax, az), az, 0, 0, 0)
        S.ground = GetTerrainHeight(ax, az)
    end}
end

local function uproot(S)
    for _, p in S.props or {} do
        if not p:BeenDestroyed() then
            p:Destroy()
        end
    end
end

local function up(p)
    local q = p:GetOrientation()
    local x, y, z, w = q[1], q[2], q[3], q[4]
    return 2 * (x * y - w * z), 1 - 2 * (x * x + z * z), 2 * (y * z + w * x)
end

local function up_x(S)
    local x = up(S.props.tree)
    return x
end

local function up_y(S)
    local _, y = up(S.props.tree)
    return y
end

local function up_z(S)
    local _, _, z = up(S.props.tree)
    return z
end

local function height(S)
    return S.props.tree:GetPosition()[2] - S.ground
end

local function uprooted(S)
    return height(S) - 0.1 * S.props.tree:GetBlueprint().SizeX
end

local function whack(nx, ny, nz, force, breaks)
    return {'run', function(S)
        S.motor = S.props.tree:FallDown()
        S.whacked = S.motor:Whack(nx, ny, nz, force, breaks)
    end}
end

local function sink(S)
    S.props.tree:SinkAway(-0.1)
end

DT.Scene({name = 'pf01-falls-tick-by-tick',
    case = C .. 'A whacked tree falls over tick by tick toward the whack',
    units = {},
    steps = {
        plant('tree', nil, 0, 0),
        whack(1, 0, 0, 0.25, true),
        {'wait', 1},
        {'check', 'up.x', up_x, {near = math.sin(0.25), tol = 1e-5}},
        {'check', 'up.y', up_y, {near = math.cos(0.25), tol = 1e-5}},
        {'wait', 1},
        {'check', 'up.x', up_x, {near = math.sin(0.525), tol = 1e-5}},
        {'till', function(S) return up_x(S) > 1 - 1e-5 end, 3, as = 'down', expect = {eq = 3}, upto = 50},
        {'check', 'up.x', up_x, {near = 1, tol = 1e-5}},
        {'check', 'up.y', up_y, {near = 0, tol = 1e-5}},
        {'run', function(S) S.lying = S.props.tree:GetOrientation() end},
        {'watch', 'still', function(S)
            local q, was = S.props.tree:GetOrientation(), S.lying
            return q[1] == was[1] and q[2] == was[2] and q[3] == was[3] and q[4] == was[4]
        end, 10, 'count', {eq = 10}},
    },
    budget = 80, after = uproot})

DT.Scene({name = 'pf02-sways-back',
    case = C .. 'A tree whacked without breaking sways back upright',
    units = {},
    steps = {
        plant('tree', nil, 0, 0),
        whack(0, 0, -1, 0.05, false),
        {'watch', 'sway', function(S) return math.abs(up_z(S)) end, 40, 'max', {gt = 0.04}},
        {'check', 'up.y', up_y, {near = 1, tol = 1e-3}},
    },
    budget = 60, after = uproot})

local turns = {
    b1 = {1, 0, 0, 1, true, {
        {1, {-2.09563567e-008, 0, -0.47942552, 0.87758255}},
        {2, {-3.09086197e-008, -2.66453526e-015, -0.707106769, 0.707106829}}}},
    b2 = {0.6, 0, 0.8, 1, true, {
        {1, {0.383540422, 0, -0.287655324, 0.87758255}},
        {2, {0.565685451, 0, -0.424264133, 0.707106829}}}},
    b3 = {-0.3, 0, -0.954, 1, true, {
        {1, {-0.457345426, 0, 0.143819377, 0.87758255}},
        {2, {-0.674540699, 1.4901163e-008, 0.212119818, 0.707106769}}}},
    w1 = {0, 0, 1, 0.25, true, {
        {1, {0.124674723, 0, 0, 0.992197692}},
        {2, {0.259495735, 0, 0, 0.965744317}},
        {3, {0.413459301, 0, 0, 0.910522699}},
        {4, {0.591263711, 0, 0, 0.806478322}},
        {5, {0.707106829, 0, 0, 0.707106829}}}},
    s1 = {0.8, 0, -0.6, 0.3, false, {
        {1, {-0.0896629095, 0, -0.119550526, 0.9887712}},
        {3, {-0.0449577682, 1.86264493e-009, -0.0599437021, 0.997188807}},
        {4, {7.33892769e-009, 1.62981473e-009, 1.4901163e-008, 1}},
        {5, {0.0224947315, 1.74375037e-009, 0.0299929753, 0.999297082}},
        {7, {0.0112493271, 1.86264493e-009, 0.0149991093, 0.999824226}},
        {8, {-1.30105784e-008, 1.84809323e-009, -1.86264515e-008, 1}}}},
    s2 = {-1, 0, 0, 0.05, false, {
        {1, {-1.09266884e-009, 0, 0.0249973498, 0.999687493}},
        {4, {7.77156117e-016, 0, -1.86264515e-008, 1}}}},
}

for _, name in {'b1', 'b2', 'b3', 'w1', 's1', 's2'} do
    local row = turns[name]
    DT.Scene({name = 'pf03-turns-' .. name,
        case = C .. 'A whacked tree turns as the original game\'s, to the bit',
        units = {},
        steps = {
            plant('tree', nil, 0, 0),
            whack(row[1], row[2], row[3], row[4], row[5]),
            {'run', function(S) S.k, S.want, S.next, S.first = 0, {0, 0, 0, 1}, 1, 'none' end},
            {'watch', 'turns', function(S)
                S.k = S.k + 1
                local at = row[6][S.next]
                if at and at[1] == S.k then
                    S.want = at[2]
                    S.next = S.next + 1
                end
                local q = S.props.tree:GetOrientation()
                for i = 1, 4 do
                    if q[i] ~= S.want[i] then
                        if S.first == 'none' then
                            S.first = S.k
                        end
                        return false
                    end
                end
                return true
            end, 15, 'count', {eq = 15}},
            {'check', 'first_off', function(S) return S.first end, {eq = 'none'}},
        },
        budget = 30, after = uproot})
end

DT.Scene({name = 'pf04-whack-waits-for-motor',
    case = C .. 'MotorFallDown:Whack leaves the tree standing until its motor runs',
    units = {},
    steps = {
        plant('tree', nil, 0, 0),
        whack(1, 0, 0, 0.25, true),
        {'check', 'up.y', up_y, {near = 1, tol = 1e-6}},
        {'check', 'returns.motor', function(S) return S.whacked == S.motor end, {eq = true}},
    },
    budget = 10, after = uproot})

DT.Scene({name = 'pf05-sinks',
    case = C .. 'A tree told to sink goes down a tenth of its rate a tick',
    units = {},
    steps = {
        plant('tree', nil, 0, 0),
        {'run', sink},
        {'wait', 20},
        {'check', 'height', height, {near = -0.2, tol = 1e-4}},
        {'wait', 20},
        {'check', 'height', height, {near = -0.4, tol = 1e-4}},
    },
    budget = 50, after = uproot})

DT.Scene({name = 'pf06-sinking-falls-uproots',
    case = C .. 'A sinking tree told to fall stops sinking and uproots',
    units = {},
    steps = {
        plant('tree', nil, 0, 0),
        {'run', sink},
        {'wait', 20},
        {'check', 'height', height, {near = -0.2, tol = 1e-4}},
        {'run', function(S) S.sunk, S.held, S.whacked_at = height(S), 0, S:t() end},
        whack(1, 0, 0, 0.1, true),
        {'till', function(S)
            if S:t() == S.whacked_at then
                return false
            end
            if up_y(S) < math.cos(0.785398) then
                return true
            end
            if height(S) ~= S.sunk then
                S.moved = S.moved or S.held
            end
            S.held = S.held + 1
            return false
        end, 50, as = 'tips', expect = {ge = 0}},
        {'check', 'held', function(S) return S.held end, {gt = 1}},
        {'check', 'moved_held', function(S) return S.moved or 'none' end, {eq = 'none'}},
        {'check', 'rises', function(S) return height(S) - S.sunk end, {gt = 0}},
        {'wait', 20},
        {'check', 'uprooted', uprooted, {near = 0, tol = 1e-4}},
        {'wait', 20},
        {'check', 'uprooted', uprooted, {near = 0, tol = 1e-4}},
    },
    budget = 130, after = uproot})

DT.Scene({name = 'pf07-falling-sinks',
    case = C .. 'A falling tree told to sink stops falling and sinks',
    units = {},
    steps = {
        plant('tree', nil, 0, 0),
        whack(1, 0, 0, 0.1, true),
        {'wait', 2},
        {'check', 'height', height, {eq = 0}},
        {'check', 'leans', up_x, {gt = 0}},
        {'run', function(S) S.leaning = S.props.tree:GetOrientation() end},
        {'run', sink},
        {'wait', 20},
        {'check', 'height', height, {near = -0.2, tol = 1e-4}},
        {'check', 'same_turn', function(S)
            local q, was = S.props.tree:GetOrientation(), S.leaning
            return q[1] == was[1] and q[2] == was[2] and q[3] == was[3] and q[4] == was[4]
        end, {eq = true}},
    },
    budget = 40, after = uproot})

local spellings = {
    {'plain', '/env/evergreen/props/trees/pine06_big_v1_prop.bp'},
    {'cased', '/env/Evergreen/Props/Trees/Pine06_Big_V1_prop.bp'},
    {'back', '\\env\\evergreen\\props\\trees\\Pine06_Big_V1_prop.bp'},
}

for _, each in spellings do
    local how, id = each[1], each[2]
    DT.Scene({name = 'pf08-id-lower-' .. how,
        case = C .. 'A script-made prop\'s blueprint id is in lower case with forward slashes',
        units = {},
        steps = {
            plant('tree', big_pine, 0, 0),
            {'run', function(S)
                local x, z = S.ox + 5, S.oz
                S.props.made = CreatePropHPR(id, x, GetTerrainHeight(x, z), z, 0, 0, 0)
                S.props.at_bone = S.props.tree:CreatePropAtBone(0, id)
            end},
            {'check', 'hpr', function(S) return S.props.made:GetBlueprint().BlueprintId end, {eq = big_pine}},
            {'check', 'at_bone', function(S) return S.props.at_bone:GetBlueprint().BlueprintId end, {eq = big_pine}},
        },
        budget = 10, after = uproot})
end
