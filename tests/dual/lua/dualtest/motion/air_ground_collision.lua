local C = 'test_air_ground_collision.cpp: '

local function flier(size_x, offset_y, elevation, land_time, ground_offset)
    return {chassis = 'air', weapons = {},
        set = {SizeX = size_x, SizeY = 1, SizeZ = 1, CollisionOffsetY = offset_y, SizeSphere = false,
            Footprint = {SizeX = size_x, SizeZ = 1},
            Air = {Winged = false, MaxAirspeed = 10, MinAirspeed = 0, StartTurnDistance = 5, AutoLandTime = land_time},
            Physics = {MaxSpeed = 10, Elevation = elevation, GroundCollisionOffset = ground_offset}}}
end

DT.Blueprint('dtmg_deep', flier(1, -5, 3, 0, 0))
DT.Blueprint('dtmg_wide', flier(2, -5, 3, 0, 0))
DT.Blueprint('dtmg_ball', flier(1, 0, 10, 1, 1.6))
DT.Blueprint('dtmg_flatball', flier(1, 0, 10, 1, 0))

local function height(S)
    local p = S:u('u'):GetPosition()
    return p[2] - GetSurfaceHeight(p[1], p[3])
end

local function grounded(S)
    local p = S:u('u'):GetPosition()
    Warp(S:u('u'), {p[1], GetSurfaceHeight(p[1], p[3]), p[3]})
end

local function hear_vert(S)
    local u = S:u('u')
    local was = u.OnMotionVertEventChange
    u.OnMotionVertEventChange = function(self, new, old)
        S.vert = new
        if was then
            return was(self, new, old)
        end
    end
end

DT.Scene({name = 'ag03-ground-within-twice-size-deep',
    case = C .. 'The ground is looked for only within twice the flier\'s larger size across of it',
    units = {{'u', 'dtmg_deep', 1, 0, 0}},
    steps = {
        {'run', grounded},
        {'wait', 50},
        {'watch', 'low', height, 50, 'min', {near = 3, tol = 0.05}},
    },
    budget = 110})

DT.Scene({name = 'ag03-ground-within-twice-size-wide',
    case = C .. 'The ground is looked for only within twice the flier\'s larger size across of it',
    units = {{'u', 'dtmg_wide', 1, 0, 0}},
    steps = {
        {'run', grounded},
        {'wait', 50},
        {'watch', 'low', height, 50, 'min', {gt = 3.5}},
    },
    budget = 110})

local function lands(expect)
    return {
        {'run', function(S)
            hear_vert(S)
            S:u('u'):SetCollisionShape('Sphere', 0, 0, 0, 1.6)
        end},
        {'till', function(S) return S.vert == 'Bottom' end, 400, as = 'lands', expect = {ge = 0}},
        {'check', 'layer', function(S) return S:layer('u') end, {eq = 'Land'}},
        {'check', 'height', height, expect},
    }
end

DT.Scene({name = 'ag06-sphere-ground-offset',
    case = C .. 'A sphere touches the ground within its radius less GroundCollisionOffset',
    units = {{'u', 'dtmg_ball', 1, 0, 0}},
    steps = lands({lt = 0.1}),
    budget = 410})

DT.Scene({name = 'ag06-sphere-no-offset',
    case = C .. 'A sphere touches the ground within its radius less GroundCollisionOffset',
    units = {{'u', 'dtmg_flatball', 1, 0, 0}},
    steps = lands({gt = 1.4, le = 1.6}),
    budget = 410})
