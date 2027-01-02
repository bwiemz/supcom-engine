local C = 'test_hover_step.cpp: '

DT.Blueprint('dtmh_hover', {base = 'uel0203',
    set = {Physics = {MaxSpeed = 2, MaxAcceleration = 2, MaxBrake = 2, TurnRate = 180, TurnFacingRate = 30,
        TurnRadius = 0, Elevation = 0.25, WobbleFactor = 0, RotateBodyWhileMoving = false}}})
DT.Blueprint('dtmh_gunner', {base = 'uel0203', weapons = {{SlavedToBodyArcRange = 30, MaxRadius = 40}},
    set = {Physics = {MaxSpeed = 2, MaxAcceleration = 2, MaxBrake = 2, TurnRate = 180, TurnFacingRate = 30,
        TurnRadius = 0, Elevation = 0.25, WobbleFactor = 0, RotateBodyWhileMoving = false}}})
DT.Blueprint('dtmh_walker', {chassis = 'land', weapons = {},
    set = {Physics = {MaxSpeed = 2, MaxAcceleration = 2, MaxBrake = 2, TurnRate = 180, TurnRadius = 0}}})

local function yaw(S, label)
    local q = S:u(label):GetOrientation()
    local x, y, z, w = q[1], q[2], q[3], q[4]
    return math.atan2(2 * (x * z + w * y), 1 - 2 * (x * x + y * y)) * 180 / math.pi
end

local function wrap(deg)
    while deg > 180 do
        deg = deg - 360
    end
    while deg <= -180 do
        deg = deg + 360
    end
    return deg
end

local function lingers(label)
    return {'run', function(S) S:u(label).OnKilled = function(self) end end}
end

local function velocity(S, label)
    local vx, vy, vz = S:u(label):GetVelocity()
    return {vx, vy, vz}
end

DT.Scene({name = 'hs02-hover-turns-at-facing-rate',
    case = C .. 'A hover on its path turns its body at its TurnFacingRate toward the path\'s way',
    units = {{'h', 'dtmh_hover', 1, -30, 0}},
    steps = {
        {'run', function(S) S.last = yaw(S, 'h') end},
        {'move', 'h', 30, 0},
        {'watch', 'turn_a_second', function(S)
            S.yaws = S.yaws or {S.last}
            table.insert(S.yaws, yaw(S, 'h'))
            local n = table.getn(S.yaws)
            if n <= 10 then
                return 0
            end
            return math.abs(wrap(S.yaws[n] - S.yaws[n - 10]))
        end, 60, 'max', {le = 30.5}},
        {'check', 'faces_way', function(S)
            local v = velocity(S, 'h')
            return wrap(yaw(S, 'h') - math.atan2(v[1], v[3]) * 180 / math.pi)
        end, {near = 0, tol = 1}},
    },
    budget = 70})

DT.Scene({name = 'hs03-hover-faces-slaved-target',
    case = C .. 'A hover on its path faces its slaved weapon\'s target as it goes',
    units = {{'h', 'dtmh_gunner', 1, -30, 0, heading = 90}, {'foe', 'dtmh_walker', 2, -20, 15}},
    steps = {
        {'run', function(S) S:u('h'):GetWeapon(1):SetTargetEntity(S:u('foe')) end},
        {'move', 'h', 10, 0},
        {'wait', 40},
        {'check', 'moved', function(S) return S:off('h', -30, 0) end, {gt = 1}},
        {'check', 'target', function(S) return S:target('h', 1) end, {eq = 'foe'}},
        {'check', 'faces_foe', function(S) return S:bearing('h', 'foe') end, {lt = 6}},
    },
    budget = 50})

DT.Scene({name = 'hs05-killed-keeps-velocity',
    case = C .. 'A unit killed on the move keeps its motion\'s last velocity as it dies',
    units = {{'w', 'dtmh_walker', 1, -30, 0}},
    steps = {
        lingers('w'),
        {'move', 'w', 30, 10},
        {'wait', 20},
        {'run', function(S)
            S.last = velocity(S, 'w')
            S:u('w'):Kill()
        end},
        {'check', 'moving', function(S) return S.last[1] end, {gt = 0.1}},
        {'watch', 'kept', function(S)
            local v = velocity(S, 'w')
            return S:u('w'):IsDead() and v[1] == S.last[1] and v[2] == S.last[2] and v[3] == S.last[3]
        end, 3, 'count', {eq = 3}},
    },
    budget = 40})

for _, each in {'dtmh_hover', 'dtmh_walker'} do
    local bp = each
    DT.Scene({name = 'hs08-killed-motion-stops-' .. bp,
        case = C .. 'A unit killed on the move has its motion stop as it dies',
        units = {{'u', bp, 1, -30, 0}},
        steps = {
            {'run', function(S)
                local u = S:u('u')
                local was = u.OnMotionHorzEventChange
                u.OnMotionHorzEventChange = function(self, new, old)
                    table.insert(S.heard, new)
                    if was then
                        return was(self, new, old)
                    end
                end
                S.heard = {}
            end},
            lingers('u'),
            {'move', 'u', 30, 10},
            {'wait', 20},
            {'check', 'moving', function(S) return S:speed('u') end, {gt = 0.5}},
            {'run', function(S)
                S:u('u'):Kill()
                S.heard = {}
            end},
            {'wait', 3},
            {'check', 'dead', function(S) return S:u('u'):IsDead() end, {eq = true}},
            {'check', 'heard', function(S) return table.concat(S.heard, ' ') end, {eq = 'Stopped'}},
        },
        budget = 40})
end
