local surface = {Land = 'Land|Water|Seabed', Water = 'Land|Water|Seabed', Sub = 'Land|Water|Seabed',
    Seabed = 'Land|Water|Seabed', Air = 'Land|Water|Seabed'}

local function gun(range, more)
    local w = {MaxRadius = range, FireTargetLayerCapsTable = surface}
    for k, v in more or {} do
        w[k] = v
    end
    return w
end

DT.Blueprint('dtga_t10', {chassis = 'land', weapons = {gun(10)}})
DT.Blueprint('dtga_t18', {chassis = 'land', weapons = {gun(18)}})
DT.Blueprint('dtga_t10_tries6', {chassis = 'land', weapons = {gun(10, {AttackGroundTries = 6})}})
DT.Blueprint('dtga_t10_noground', {chassis = 'land', weapons = {gun(10, {CannotAttackGround = true})}})
DT.Blueprint('dtga_pd10', {chassis = 'structure', weapons = {gun(10)}})

local function target(a, i)
    return function(S) return S:target(a, i) end
end
local function on(a, i, t)
    return function(S) return S:target(a, i) == t end
end
local function qlen(a)
    return function(S) return S:qlen(a) end
end
local function off(a, x, z)
    return function(S) return S:off(a, x, z) end
end
local function fired(a, n)
    return function(S) return S:fired(a, 1) >= n end
end
local function shots(a)
    return function(S) return S:fired(a, 1) end
end
local function at_rest_on(a, point)
    return function(S) return S:qlen(a) > 0 and S:speed(a) < 0.01 and S:target(a, 1) == point end
end

local C = 'test_ground_attack.cpp: '

DT.Scene({name = 'ga01-in-range', budget = 200,
    case = C .. 'A ground attack brings its unit within range, and its weapon takes the point',
    units = {{'u', 'dtga_t10', 1, 0, 0}},
    steps = {
        {'attack_ground', 'u', 40, 0},
        {'till', at_rest_on('u', 'ground@40.00,0.00'), 190, as = 'rests'},
        {'check', 'queue', qlen('u'), {eq = 1}},
        {'check', 'off', off('u', 40, 0), {le = 10, gt = 5}},
    }})

DT.Scene({name = 'ga02-abreast', budget = 300,
    case = C .. 'A ground attack\'s units make for the square about the point, keeping their breadth',
    units = {{'a', 'dtga_t18', 1, -30, -7, heading = 90}, {'b', 'dtga_t18', 1, -30, 7, heading = 90}},
    steps = {
        {'attack_ground', 'a', 50, 0},
        {'attack_ground', 'b', 50, 0},
        {'till', function(S)
            return at_rest_on('a', 'ground@50.00,0.00')(S) and at_rest_on('b', 'ground@50.00,0.00')(S)
        end, 290, as = 'rest'},
        {'check', 'a.off', off('a', 50, 0), {le = 18}},
        {'check', 'b.off', off('b', 50, 0), {le = 18}},
        {'check', 'a.z', function(S) local x, z = S:xz('a') return z end, {near = -7, tol = 1}},
        {'check', 'b.z', function(S) local x, z = S:xz('b') return z end, {near = 7, tol = 1}},
    }})

DT.Scene({name = 'ga03-never-ends', budget = 150,
    case = C .. 'A ground attack with no order after it never ends',
    units = {{'u', 'dtga_t10', 1, 0, 0, listen = {1}}},
    steps = {
        {'attack_ground', 'u', 5, 0},
        {'till', on('u', 1, 'ground@5.00,0.00'), 10, as = 'takes', upto = 60},
        {'till', fired('u', 5), 100, as = 'fires.5'},
        {'wait', 20},
        {'check', 'queue', qlen('u'), {eq = 1}},
        {'check', 'target', target('u', 1), {eq = 'ground@5.00,0.00'}},
        {'move', 'u', 0, 22},
        {'till', on('u', 1, 'none'), 2, as = 'goes.round', upto = 10},
        {'check', 'queue.after', qlen('u'), {eq = 2}},
    }})

for _, each in {{'default', 'dtga_t10', 3}, {'own', 'dtga_t10_tries6', 6}} do
    local name, bp, tries = each[1], each[2], each[3]
    local steps = {
        {'attack_ground', 'u', 5, 0},
        {'move', 'u', 0, 22},
        {'till', on('u', 1, 'ground@5.00,0.00'), 10, as = 'takes', upto = 60},
        {'till', fired('u', tries - 1), 150, as = 'fires.fewer'},
        {'check', 'attacks.fewer', target('u', 1), {eq = 'ground@5.00,0.00'}},
        {'check', 'queue.fewer', qlen('u'), {eq = 2}},
        {'till', on('u', 1, 'none'), 30, as = 'goes.round'},
        {'check', 'shots', shots('u'), {eq = tries}},
        {'check', 'queue.round', qlen('u'), {eq = 2}},
    }
    if tries == 3 then
        table.insert(steps, {'till', function(S) return S:qlen('u') == 1 end, 150, as = 'moved'})
        table.insert(steps, {'watch', 'attack.stays', function(S) return S:qlen('u') == 1 end, 100, 'count',
            {eq = 100}})
    end
    DT.Scene({name = 'ga04-tries-' .. name, budget = tries == 3 and 400 or 200,
        case = C .. (tries == 3 and 'After AttackGroundTries shots, a ground attack goes to the back of the queue'
            or 'A weapon\'s own AttackGroundTries counts'),
        units = {{'u', bp, 1, 0, 0, listen = {1}}},
        steps = steps})
end

DT.Scene({name = 'ga06-cannot-attack-ground', budget = 200,
    case = C .. 'A weapon that cannot attack the ground never takes the point',
    units = {{'u', 'dtga_t10_noground', 1, 0, 0}, {'v', 'dtga_t10', 1, 0, 20}},
    steps = {
        {'attack_ground', 'u', 30, 0},
        {'attack_ground', 'v', 30, 20},
        {'wait', 150},
        {'check', 'queue', qlen('u'), {eq = 1}},
        {'check', 'off', off('u', 30, 0), {le = 1.5}},
        {'check', 'target', target('u', 1), {eq = 'none'}},
        {'check', 'other.target', target('v', 1), {eq = 'ground@30.00,20.00'}},
    }})

DT.Scene({name = 'ga08-structure', budget = 60,
    case = C .. 'A structure gives up an attack on a point out of its range, and fires at one within it',
    units = {{'u', 'dtga_pd10', 1, 0, 0}},
    steps = {
        {'attack_ground', 'u', 20, 0},
        {'wait', 5},
        {'check', 'queue.far', qlen('u'), {eq = 0}},
        {'check', 'target.far', target('u', 1), {eq = 'none'}},
        {'attack_ground', 'u', 6, 0},
        {'till', on('u', 1, 'ground@6.00,0.00'), 2, as = 'takes', upto = 30},
        {'check', 'queue.near', qlen('u'), {eq = 1}},
    }})

DT.Scene({name = 'ga09-order-gone', budget = 80,
    case = C .. 'The order gone, its point goes; a script\'s ground target stays',
    units = {{'u', 'dtga_t10', 1, 0, 0}},
    steps = {
        {'attack_ground', 'u', 5, 0},
        {'till', on('u', 1, 'ground@5.00,0.00'), 10, as = 'takes', upto = 60},
        {'clear', 'u'},
        {'move', 'u', 0, 6},
        {'till', on('u', 1, 'none'), 1, as = 'drops', upto = 10},
        {'run', function(S) S:u('u'):GetWeapon(1):SetTargetGround(S:at(4, 6)) end},
        {'watch', 'script.target', on('u', 1, 'ground@4.00,6.00'), 20, 'count', {eq = 20}},
    }})
