local surface = {Land = 'Land|Water|Seabed', Water = 'Land|Water|Seabed', Sub = 'Land|Water|Seabed',
    Seabed = 'Land|Water|Seabed', Air = 'Land|Water|Seabed'}

local function gun(more)
    local w = {MaxRadius = 40, FireTargetLayerCapsTable = surface, AlwaysRecheckTarget = false,
        TargetCheckInterval = 100}
    for k, v in more or {} do
        w[k] = v
    end
    return w
end

DT.Blueprint('dthf_target', {chassis = 'land', weapons = {}})
DT.Blueprint('dthf_plain', {chassis = 'land', weapons = {gun()}})
DT.Blueprint('dthf_slaved', {chassis = 'land', weapons = {gun({SlavedToBody = true})}})
DT.Blueprint('dthf_slaved30', {chassis = 'land', weapons = {gun({SlavedToBody = true, SlavedToBodyArcRange = 30})}})
DT.Blueprint('dthf_slaved180', {chassis = 'land', weapons = {gun({SlavedToBody = true, SlavedToBodyArcRange = 180})}})
DT.Blueprint('dthf_two_slaved', {chassis = 'land', weapons = {gun({SlavedToBody = true}), gun({SlavedToBody = true})}})
DT.Blueprint('dthf_angle60', {chassis = 'land', weapons = {gun({SlavedToBody = true})}, set = {AI = {AttackAngle = 60}}})
DT.Blueprint('dthf_angle10', {chassis = 'land', weapons = {gun()}, set = {AI = {AttackAngle = 10}}})
local arc = {HeadingArcCenter = 0, HeadingArcRange = 60, AlwaysRecheckTarget = true, TargetCheckInterval = 0.1,
    MaxRadius = 25}
local control = {AlwaysRecheckTarget = true, TargetCheckInterval = 0.1, MaxRadius = 25}
local slaved_arc = {SlavedToBody = true, HeadingArcCenter = 0, HeadingArcRange = 60, AlwaysRecheckTarget = true,
    TargetCheckInterval = 0.1, MaxRadius = 25}
DT.Blueprint('dthf_arc_tank', {chassis = 'land', weapons = {gun(slaved_arc)}})
DT.Blueprint('dthf_arc_tower', {chassis = 'structure', weapons = {gun(slaved_arc), gun(control)}})
DT.Blueprint('dthf_arc_plain', {chassis = 'land', weapons = {gun(arc), gun(control)}})
DT.Blueprint('dthf_rapid', {chassis = 'land', weapons = {gun({SlavedToBody = true, Damage = 1, RateOfFire = 10,
    MuzzleVelocity = 30, FiringTolerance = 2, FiringRandomness = 0, TurretYawSpeed = 3600})}})

local function wrap(d)
    while d > 180 do
        d = d - 360
    end
    while d <= -180 do
        d = d + 360
    end
    return d
end
local function deg(S, a)
    return S:u(a):GetHeading() * 180 / math.pi
end
local function heading(a)
    return function(S) return wrap(deg(S, a)) end
end
local function faces(a, d, tol)
    return function(S) return math.abs(wrap(deg(S, a) - d)) < tol end
end
local function bearing_to(S, a, b)
    local ax, az = S:xz(a)
    local bx, bz = S:xz(b)
    return math.atan2(bx - ax, bz - az) * 180 / math.pi
end
local function faces_unit(a, b, tol)
    return function(S) return math.abs(wrap(deg(S, a) - bearing_to(S, a, b))) < tol end
end
local function bearing_xz(x, z, d, dist)
    return x + dist * math.sin(d * math.pi / 180), z + dist * math.cos(d * math.pi / 180)
end
local function aim(a, i, t)
    return function(S) S:u(a):GetWeapon(i):SetTargetEntity(S:u(t)) end
end
local function target(a, i)
    return function(S) return S:target(a, i) end
end
local function foe(label, x, z, d, dist)
    local fx, fz = bearing_xz(x, z, d, dist)
    return {label, 'dthf_target', 2, fx, fz}
end

local C = 'test_hull_facing.cpp: '

do
    local wx, wz = bearing_xz(0, 0, 31, 20)
    DT.Scene({name = 'hf01-arc-then-half', budget = 80,
        case = C .. 'A slaved weapon\'s target turns the hull past its arc, until under half of it',
        units = {{'u', 'dthf_slaved30', 1, 0, 0}, foe('f', 0, 0, 20, 20)},
        steps = {
            {'run', aim('u', 1, 'f')},
            {'wait', 50},
            {'check', 'heading.inside', heading('u'), {near = 0, tol = 0.01}},
            {'warp', 'f', wx, wz},
            {'wait', 10},
            {'check', 'heading.turned', heading('u'), {near = 18, tol = 0.05}},
        }})
end

DT.Scene({name = 'hf02-default-arc', budget = 30,
    case = C .. 'The default arc is 1 degree; a weapon not slaved, or an arc of 180, turns nothing',
    units = {{'dflt', 'dthf_slaved', 1, -30, 0}, {'unslaved', 'dthf_plain', 1, 0, 0}, {'wide', 'dthf_slaved180', 1, 30, 0},
             foe('f1', -30, 0, 2, 20), foe('f2', 0, 0, 2, 20), foe('f3', 30, 0, 2, 20)},
    steps = {
        {'run', function(S)
            aim('dflt', 1, 'f1')(S)
            aim('unslaved', 1, 'f2')(S)
            aim('wide', 1, 'f3')(S)
        end},
        {'wait', 5},
        {'check', 'default', heading('dflt'), {near = 2, tol = 0.5}},
        {'check', 'unslaved', heading('unslaved'), {near = 0, tol = 0.01}},
        {'check', 'wide', heading('wide'), {near = 0, tol = 0.01}},
    }})

DT.Scene({name = 'hf03-first-slaved-decides', budget = 80,
    case = C .. 'The first slaved weapon with a target decides',
    units = {{'u', 'dthf_two_slaved', 1, 0, 0}, foe('left', 0, 0, -40, 20), foe('right', 0, 0, 40, 20)},
    steps = {
        {'weapon', 'u', 1, false},
        {'weapon', 'u', 2, false},
        {'run', aim('u', 2, 'right')},
        {'till', faces('u', 40, 0.5), 20, as = 'turns.second'},
        {'run', aim('u', 1, 'left')},
        {'till', faces('u', -40, 0.5), 40, as = 'turns.first'},
    }})

local function watch_path(S)
    local vx, vy, vz = S:u('u'):GetVelocity()
    if S:speed('u') >= 2.7 then
        local travel = math.atan2(vx, vz) * 180 / math.pi
        local h = deg(S, 'u')
        S.faced = math.abs(wrap(h - travel)) < 1 and math.abs(wrap(h - bearing_to(S, 'u', 'f'))) > 30
    end
    return S:qlen('u') == 0
end

DT.Scene({name = 'hf04-path-then-target', budget = 200,
    case = C .. 'Moving, the hull faces its path; arrived, it turns to the target',
    units = {{'u', 'dthf_slaved', 1, 0, 0}, {'f', 'dthf_target', 2, 20, 24}},
    steps = {
        {'run', aim('u', 1, 'f')},
        {'move', 'u', 20, 0},
        {'till', watch_path, 120, as = 'arrives'},
        {'check', 'faced.path', function(S) return S.faced end, {eq = true}},
        {'till', faces_unit('u', 'f', 0.82), 60, as = 'turns.to.target'},
    }})

DT.Scene({name = 'hf05-attack-angle', budget = 60,
    case = C .. 'AttackAngle puts the target that far off the bow, on its own side',
    units = {{'a', 'dthf_angle60', 1, -30, 0}, {'b', 'dthf_angle60', 1, 0, 0}, {'c', 'dthf_angle60', 1, 30, 0},
             foe('fa', -30, 0, 30, 20), foe('fb', 0, 0, -30, 20), foe('fc', 30, 0, 0, 20)},
    steps = {
        {'run', function(S)
            aim('a', 1, 'fa')(S)
            aim('b', 1, 'fb')(S)
            aim('c', 1, 'fc')(S)
        end},
        {'till', function(S)
            return faces('a', -30, 0.5)(S) and faces('b', 30, 0.5)(S) and faces('c', -60, 0.5)(S)
        end, 40, as = 'turned'},
    }})

do
    local gx, gz = bearing_xz(0, 0, 90, 20)
    DT.Scene({name = 'hf06-parked-attack-angle', budget = 150,
        case = C .. 'A parked attack\'s AttackAngle faces the target off the bow, every 9 ticks',
        units = {{'u', 'dthf_angle10', 1, 0, 0}, foe('f', 0, 0, 50, 20)},
        steps = {
            {'attack', 'u', 'f'},
            {'wait', 12},
            {'check', 'heading', heading('u'), {near = 40, tol = 0.5}},
            {'warp', 'f', gx, gz},
            {'wait', 1},
            {'check', 'heading.kept', heading('u'), {near = 40, tol = 0.5}},
            {'till', faces('u', 80, 0.5), 14, as = 'turns.on.cadence'},
            {'clear', 'u'},
            {'move', 'u', 0, 20},
            {'till', function(S) return S:qlen('u') == 0 end, 80, as = 'moved'},
            {'wait', 20},
            {'check', 'heading.after.move', heading('u'), {near = 0, tol = 1}},
        }})
end

local function bearing_of(a, b)
    return function(S) return math.abs(wrap(deg(S, a) - bearing_to(S, a, b))) end
end

DT.Scene({name = 'hf07-holds-out-of-arc', budget = 100,
    case = C .. 'A mobile unit\'s slaved weapon holds a target out of its arc and fires only in it',
    units = {{'tank', 'dthf_arc_tank', 1, -30, 0, listen = {1}}, {'tower', 'dthf_arc_tower', 1, 15, 0},
             {'plain', 'dthf_arc_plain', 1, 60, 0}, foe('ft', -30, 0, 180, 20), foe('fw', 15, 0, 180, 20),
             foe('fp', 60, 0, 180, 20)},
    steps = {
        {'till', function(S) return S:target('tank', 1) == 'ft' end, 60, as = 'tank.takes'},
        {'check', 'tank.takes.off', bearing_of('tank', 'ft'), {gt = 60}},
        {'till', function(S) return S:target('tower', 2) == 'fw' and S:target('plain', 2) == 'fp' end, 60,
            as = 'others.take'},
        {'watch', 'tower.aims', function(S) return S:target('tower', 1) ~= 'none' end, 10, 'count', {eq = 0}},
        {'check', 'plain.target', target('plain', 1), {eq = 'none'}},
        {'till', function(S) return S:fired('tank', 1) > 0 end, 50, as = 'tank.fires'},
        {'check', 'tank.fires.off', bearing_of('tank', 'ft'), {le = 61}},
    }})

DT.Scene({name = 'hf10-turn-in-place-events', budget = 40,
    case = C .. 'A turn in place is a move: Cruise, then Stopping, then Stopped',
    units = {{'u', 'dthf_slaved', 1, 0, 0}, foe('f', 0, 0, 90, 20)},
    steps = {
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
            aim('u', 1, 'f')(S)
        end},
        {'wait', 20},
        {'check', 'horz', function(S) return S.horz end, {eq = 'Cruise Stopping Stopped '}},
    }})

DT.Scene({name = 'hf12-brakes-straight', budget = 120,
    case = C .. 'A unit that stops to fire brakes straight on while its hull turns',
    units = {{'u', 'dthf_slaved', 1, -30, 0, heading = 90}},
    steps = {
        {'move', 'u', 60, 0},
        {'wait', 40},
        {'check', 'speed', function(S) return S:speed('u') end, {gt = 3}},
        {'run', function(S)
            local x, z = S:xz('u')
            local vx, vy, vz = S:u('u'):GetVelocity()
            S.line = {x, z, vx, vz}
            S:spawn({'f', 'dthf_target', 2, x, z + 20})
            aim('u', 1, 'f')(S)
            IssueClearCommands({S:u('u')})
            IssueAttack({S:u('u')}, S:u('f'))
        end},
        {'till', function(S) return S:speed('u') == 0 and faces_unit('u', 'f', 1)(S) end, 30, as = 'stops.turned'},
        {'check', 'on.line', function(S)
            local x, z = S:xz('u')
            local l = S.line
            return math.abs((x - l[1]) * l[4] - (z - l[2]) * l[3]) / math.sqrt(l[3] * l[3] + l[4] * l[4])
        end, {lt = 0.05}},
    }})

local function record_shots(S)
    local u = S:u('u')
    local w = u:GetWeapon(1)
    local was = w.CreateProjectileAtMuzzle
    S.shots = {}
    w.CreateProjectileAtMuzzle = function(self, muzzle)
        local p = was(self, muzzle)
        if p then
            local pos = p:GetPosition()
            local f = S:u('f'):GetPosition()
            table.insert(S.shots, {p = p, bearing = math.atan2(f[1] - pos[1], f[3] - pos[3]) * 180 / math.pi,
                heading = deg(S, 'u')})
        end
        return p
    end
    w:SetTargetEntity(S:u('f'))
end

local function read_flights(S)
    for _, s in S.shots do
        if not s.flight and not s.p:BeenDestroyed() then
            local vx, vy, vz = s.p:GetVelocity()
            s.flight = math.atan2(vx, vz) * 180 / math.pi
        end
    end
    return true
end

DT.Scene({name = 'hf13-turret-fires-along-aim', budget = 40,
    case = C .. 'A turret on a turning hull fires along its aim',
    units = {{'u', 'dthf_rapid', 1, 0, 0}, foe('f', 0, 0, 90, 20)},
    steps = {
        {'run', record_shots},
        {'watch', 'read', read_flights, 11, 'count', {eq = 11}},
        {'check', 'worst.off', function(S)
            local worst = 0
            for _, s in S.shots do
                worst = math.max(worst, math.abs(wrap((s.flight or 999) - s.bearing)))
            end
            return worst
        end, {lt = 2}},
        {'check', 'while.turning', function(S)
            local n = 0
            for _, s in S.shots do
                if math.abs(wrap(s.heading - 90)) > 1 then
                    n = n + 1
                end
            end
            return n
        end, {ge = 5}},
    }})
