local C = 'test_air_lift.cpp: '

local function flier(winged)
    return {chassis = 'air', weapons = {},
        set = {Air = {Winged = winged, MaxAirspeed = 10, MinAirspeed = 0, KLift = 3, KLiftDamping = 2.5,
            LiftFactor = 7, AutoLandTime = 0}, Physics = {MaxSpeed = 10, Elevation = 10}}}
end

DT.Blueprint('dtml_gunship', flier(false))
DT.Blueprint('dtml_fighter', flier(true))

local function height(S)
    local p = S:u('u'):GetPosition()
    return p[2] - GetSurfaceHeight(p[1], p[3])
end

local function climbs(n)
    return {
        {'run', function(S) S:u('u'):SetElevation(2) end},
        {'wait', 60},
        {'check', 'low', height, {near = 2, tol = 0.01}},
        {'run', function(S)
            S:u('u'):RevertElevation()
            IssueMove({S:u('u')}, S:at(60, 0))
            S.rises = {}
        end},
        {'till', function(S)
            local y = S:u('u'):GetPosition()[2]
            if S.y and (y ~= S.y or table.getn(S.rises) > 0) then
                table.insert(S.rises, y - S.y)
            end
            S.y = y
            return table.getn(S.rises) >= n
        end, 40, as = 'climbs', expect = {ge = 0}},
    }
end

local function rise(i)
    return function(S) return S.rises[i] end
end

local function with(steps, more)
    for _, st in more do
        table.insert(steps, st)
    end
    return steps
end

DT.Scene({name = 'al01-climbs-under-klift',
    case = C .. 'An aircraft climbs under KLift, against KLiftDamping',
    units = {{'u', 'dtml_gunship', 1, 0, 0}},
    steps = with(climbs(2), {
        {'check', 'rise1', rise(1), {near = 0.12, tol = 0.005}},
        {'check', 'rise2', rise(2), {near = 0.3282, tol = 0.01}},
    }),
    budget = 110})

DT.Scene({name = 'al02-winged-lift',
    case = C .. 'A winged aircraft climbs by its wings\' lift, LiftFactor x (up - 0.5) at most',
    units = {{'u', 'dtml_fighter', 1, 0, 0}},
    steps = with(climbs(1), {
        {'check', 'rise1', rise(1), {near = 0.0525, tol = 0.002}},
    }),
    budget = 110})

DT.Scene({name = 'al06-set-elevation',
    case = C .. 'An aircraft flies at the height SetElevation gives it, and back at RevertElevation\'s',
    units = {{'u', 'dtml_gunship', 1, 0, 0}},
    steps = {
        {'move', 'u', 60, 0},
        {'run', function(S) S:u('u'):SetElevation(1) end},
        {'till', function(S) return height(S) < 3 end, 80, as = 'comes_down'},
        {'run', function(S) S:u('u'):RevertElevation() end},
        {'till', function(S) return height(S) > 8 end, 80, as = 'climbs_back'},
    },
    budget = 170})
