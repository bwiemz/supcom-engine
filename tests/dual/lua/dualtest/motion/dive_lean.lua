local C = 'test_dive_lean.cpp: '
local heading = math.atan2(56, 21)

DT.Blueprint('dtmd_ship', {base = 'ues0103', set = {SizeX = 0.8, SizeZ = 3,
    Physics = {MaxSpeed = 6, MaxAcceleration = 6, MaxBrake = 6, TurnRate = 90}}})

local function roll(S, label)
    local q = S:u(label):GetOrientation()
    local x, y, z, w = q[1], q[2], q[3], q[4]
    return math.abs(math.asin(2 * (x * y + w * z)) * 180 / math.pi)
end

local function course(S, label)
    local q = S:u(label):GetOrientation()
    local x, y, z, w = q[1], q[2], q[3], q[4]
    return math.atan2(2 * (x * z + w * y), 1 - 2 * (x * x + y * y))
end

local function push(label, along, across)
    return {'run', function(S)
        local x = along * math.sin(heading) + across * math.cos(heading)
        local z = along * math.cos(heading) - across * math.sin(heading)
        S:u(label):RecoilImpulse(x, 0, z)
    end}
end

local function ahead(label)
    return {'run', function(S)
        local p = S:u(label):GetPosition()
        IssueMove({S:u(label)}, {p[1] + 56, p[2], p[3] + 21})
    end}
end

local function rolls(label)
    return function(S) return roll(S, label) end
end

local function refused(args)
    return function(S)
        local ok = pcall(function() S:u('s'):RecoilImpulse(unpack(args)) end)
        return ok
    end
end

DT.Scene({name = 'dl03-ship-rocks-under-way',
    case = C .. 'A ship\'s hull rocks from a recoil across it, and rights itself under way',
    site = 'water',
    units = {{'s', 'dtmd_ship', 1, 0, 0, heading = heading * 180 / math.pi},
             {'f', 'dtmd_ship', 1, 0, 20, heading = heading * 180 / math.pi}},
    steps = {
        push('s', 0, 1),
        push('f', 1, 0),
        {'watch', 'still.roll', rolls('s'), 10, 'max', {lt = 1e-3}},
        ahead('s'),
        ahead('f'),
        {'watch', 'rock.roll', function(S)
            if not S.course and S:speed('s') > 0 then
                S.course = course(S, 's')
            end
            if S.course then
                S.turn = math.max(S.turn or 0, math.abs(course(S, 's') - S.course))
            end
            S.along = math.max(S.along or 0, roll(S, 'f'))
            return roll(S, 's')
        end, 30, 'max', {gt = 4.1, lt = 4.25}},
        {'check', 'rock.turn', function(S) return S.turn end, {lt = 1e-3}},
        {'check', 'along.roll', function(S) return S.along end, {lt = 1e-3}},
        {'wait', 10},
        {'check', 'righted', rolls('s'), {lt = 0.01}},
        {'check', 'two_numbers', refused({1, 2}), {eq = false}},
        {'check', 'not_a_number', refused({1, 2, 'x'}), {eq = false}},
    },
    budget = 60})
