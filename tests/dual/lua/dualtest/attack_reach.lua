local surface = {Land = 'Land|Water|Seabed', Water = 'Land|Water|Seabed', Sub = 'Land|Water|Seabed',
    Seabed = 'Land|Water|Seabed', Air = 'Land|Water|Seabed'}
local air = {Land = 'Air', Water = 'Air', Sub = 'Air', Seabed = 'Air', Air = 'Air'}

local function land(weapons, more)
    local spec = {chassis = 'land', weapons = weapons}
    for k, v in more or {} do
        spec[k] = v
    end
    return spec
end

DT.Blueprint('dtar_target', land({}))
DT.Blueprint('dtar_static', land({}, {drop = {'MOBILE'}}))
DT.Blueprint('dtar_air', {chassis = 'air', weapons = {}})
DT.Blueprint('dtar_t10', land({{MaxRadius = 10, FireTargetLayerCapsTable = surface}}))
DT.Blueprint('dtar_t10_nd', land({{MaxRadius = 10, FireTargetLayerCapsTable = surface}}, {drop = {'DIRECTFIRE'}}))
DT.Blueprint('dtar_t10_c5', land({{MaxRadius = 10, FireTargetLayerCapsTable = surface, TargetCheckInterval = 0.5}}))
DT.Blueprint('dtar_t10_c1', land({{MaxRadius = 10, FireTargetLayerCapsTable = surface, TargetCheckInterval = 0.1}}))
DT.Blueprint('dtar_t10_c1_once', land({{MaxRadius = 10, FireTargetLayerCapsTable = surface,
    TargetCheckInterval = 0.1, AlwaysRecheckTarget = false}}))
DT.Blueprint('dtar_t30', land({{MaxRadius = 30, FireTargetLayerCapsTable = surface}}))
DT.Blueprint('dtar_t30_arc', land({{MaxRadius = 30, FireTargetLayerCapsTable = surface, HeadingArcCenter = 0,
    HeadingArcRange = 30}}, {set = {Physics = {TurnRate = 90}}}))
DT.Blueprint('dtar_t30_min6', land({{MaxRadius = 30, FireTargetLayerCapsTable = surface, MinRadius = 6}}))
DT.Blueprint('dtar_t30_air', land({{MaxRadius = 30, FireTargetLayerCapsTable = air}}))
DT.Blueprint('dtar_a30_s10', land({{MaxRadius = 30, FireTargetLayerCapsTable = air},
    {MaxRadius = 10, FireTargetLayerCapsTable = surface}}))
DT.Blueprint('dtar_s10_s25', land({{MaxRadius = 10, FireTargetLayerCapsTable = surface},
    {MaxRadius = 25, FireTargetLayerCapsTable = surface}}))
DT.Blueprint('dtar_arc_mf', land({{MaxRadius = 30, FireTargetLayerCapsTable = surface, HeadingArcCenter = 0,
    HeadingArcRange = 30}, {MaxRadius = 30, FireTargetLayerCapsTable = surface, ManualFire = true, MinRadius = 6}}))
DT.Blueprint('dtar_a30_mf30', land({{MaxRadius = 30, FireTargetLayerCapsTable = air},
    {MaxRadius = 30, FireTargetLayerCapsTable = surface, ManualFire = true}}))
DT.Blueprint('dtar_auto', land({{MaxRadius = 30, FireTargetLayerCapsTable = air, TargetCheckInterval = 0.5,
    AutoInitiateAttackCommand = true}, {MaxRadius = 10, FireTargetLayerCapsTable = surface}}))
DT.Blueprint('dtar_noauto', land({{MaxRadius = 30, FireTargetLayerCapsTable = air, TargetCheckInterval = 0.5,
    AutoInitiateAttackCommand = false}, {MaxRadius = 10, FireTargetLayerCapsTable = surface}}))
DT.Blueprint('dtar_pd10', {chassis = 'structure', weapons = {{MaxRadius = 10, FireTargetLayerCapsTable = surface}}})
DT.Blueprint('dtar_sub_air', {chassis = 'sub', weapons = {{MaxRadius = 10, FireTargetLayerCapsTable = air}}})
DT.Blueprint('dtar_sub_surface', {chassis = 'sub', weapons = {{MaxRadius = 10, FireTargetLayerCapsTable = surface}}})

local function apart(a, b)
    return function(S) return S:apart(a, b) end
end
local function qlen(a)
    return function(S) return S:qlen(a) end
end
local function target(a, i)
    return function(S) return S:target(a, i) end
end
local function on(a, i, t)
    return function(S) return S:target(a, i) == t end
end
local function rest_on(a, i, t)
    return function(S) return S:qlen(a) > 0 and S:speed(a) < 0.01 and S:target(a, i) == t end
end
local function empty(a)
    return function(S) return S:qlen(a) == 0 end
end
local function heard(a, i, kind)
    return function(S) return S:heard(a, i, kind) end
end
local function state(a, st)
    return function(S) return S:state(a, st) end
end
local function goal(a)
    return function(S) return S:goal(a) end
end
local function note_goal(S)
    S.first_goal = S:goal('u')
end
local function goal_moved(S)
    return S:goal('u') ~= S.first_goal
end

local C = 'test_attack_reach.cpp: '
local function layer(a)
    return function(S) return S:layer(a) end
end

local C = 'test_attack_reach.cpp: '

DT.Scene({name = 'ar01-closes-past-longer', trace = {'u'}, budget = 200,
    case = C .. 'An attack closes to its first weapon that can hit the target, past a longer one',
    units = {{'u', 'dtar_a30_s10', 1, 0, 0}, {'t', 'dtar_target', 2, 50, 0}},
    steps = {
        {'attack', 'u', 't'},
        {'till', rest_on('u', 2, 't'), 190, as = 'rest'},
        {'check', 'apart', apart('u', 't'), {le = 10, gt = 5}},
        {'check', 'aa.target', target('u', 1), {eq = 'none'}},
    }})

DT.Scene({name = 'ar02-first-decides', budget = 250,
    case = C .. 'The first weapon that can hit the target decides, though a later one reaches further',
    units = {{'u', 'dtar_s10_s25', 1, 0, 0}, {'t', 'dtar_target', 2, 50, 0}},
    steps = {
        {'attack', 'u', 't'},
        {'till', rest_on('u', 1, 't'), 240, as = 'rest'},
        {'check', 'apart', apart('u', 't'), {le = 10, gt = 5}},
    }})

DT.Scene({name = 'ar03-arc',
    case = C .. 'A target in range but out of its weapon\'s arc is out of reach: the attack engages once its unit has turned the arc onto it',
    units = {{'u', 'dtar_t30_arc', 1, 0, 0}, {'t', 'dtar_target', 2, 20, 0}},
    steps = {
        {'attack', 'u', 't'},
        {'till', on('u', 1, 't'), 60, as = 'engaged'},
        {'check', 'off.arc', function(S) return S:bearing('u', 't') end, {le = 30}},
    }})

DT.Scene({name = 'ar04-min-range',
    case = C .. 'Inside its weapon\'s minimum range, a unit backs off from its target and looks again 9 ticks on',
    units = {{'u', 'dtar_t30_min6', 1, 0, 0}, {'t', 'dtar_target', 2, 0, 2}},
    steps = {
        {'attack', 'u', 't'},
        {'till', on('u', 1, 't'), 120, as = 'engaged', expect = {ge = 11, le = 120}},
        {'check', 'apart', apart('u', 't'), {gt = 6}},
    }})

for _, each in {true, false} do
    local mobile = each
    DT.Scene({name = 'ar05-goal-' .. (mobile and 'mobile' or 'static'), trace = {'u'},
        case = C .. 'Closing in, a unit keeps its goal till a MOBILE target is more than 10 off where it was when the goal was set',
        units = {{'u', 'dtar_t10', 1, 0, 0}, {'t', mobile and 'dtar_target' or 'dtar_static', 2, 60, 0}},
        steps = {
            {'attack', 'u', 't'},
            {'wait', 2},
            {'run', note_goal},
            {'check', 'goal', goal('u')},
            {'warp', 't', 60, 6},
            {'wait', 3},
            {'check', 'goal.moved.6', goal_moved, {eq = false}},
            {'warp', 't', 60, 12},
            {'wait', 2},
            {'check', 'goal.moved.12', goal_moved, {eq = mobile}},
            {'check', 'goal.12', goal('u')},
        }})
end

for _, each in {true, false} do
    local whole = each
    DT.Scene({name = 'ar06-goal-outside-' .. (whole and 'whole-map' or 'playable'), solo = true, trace = {'u'},
        case = C .. 'Closing in, a unit keeps its goal when its MOBILE target moves out of where its army may go',
        units = {{'u', 'dtar_t10', 1, 0, 0}, {'t', 'dtar_target', 2, 60, 0}},
        steps = {
            {'run', function(S)
                SetPlayableRect(S.ox - 100, S.oz - 100, S.ox + 120, S.oz + 10)
                SetIgnorePlayableRect(S:army(1), whole)
            end},
            {'attack', 'u', 't'},
            {'wait', 2},
            {'run', note_goal},
            {'warp', 't', 60, 12},
            {'wait', 2},
            {'check', 'goal.moved', goal_moved, {eq = whole}},
            {'check', 'goal', goal('u')},
            {'wait', 5},
            {'check', 'goal.moved.later', goal_moved, {eq = whole}},
        },
        after = function(S)
            SetIgnorePlayableRect(S:army(1), false)
            SetPlayableRect(0, 0, ScenarioInfo.size[1], ScenarioInfo.size[2])
        end})
end

DT.Scene({name = 'ar07-manual-fire-backs-off',
    case = C .. 'A ManualFire weapon with the target inside its minimum range has its unit back off while no weapon has a solution',
    units = {{'u', 'dtar_arc_mf', 1, 0, 0}, {'t', 'dtar_target', 2, 3, 0}},
    steps = {
        {'attack', 'u', 't'},
        {'watch', 'farthest', apart('u', 't'), 30, 'max', {gt = 4}},
    }})

DT.Scene({name = 'ar08-manual-fire-keeps', case = C .. 'An attack keeps when only a ManualFire weapon can hit the target',
    units = {{'u', 'dtar_a30_mf30', 1, 0, 0}, {'t', 'dtar_target', 2, 40, 0}},
    steps = {
        {'attack', 'u', 't'},
        {'wait', 5},
        {'check', 'queue', qlen('u'), {ge = 1}},
    }})

DT.Scene({name = 'ar09-switched-off',
    case = C .. 'An attack keeps while its unit\'s only weapon is switched off, and engages once it is on',
    units = {{'u', 'dtar_t30', 1, 0, 0}, {'t', 'dtar_target', 2, 10, 0}},
    steps = {
        {'weapon', 'u', 1, false},
        {'attack', 'u', 't'},
        {'wait', 20},
        {'check', 'queue', qlen('u'), {ge = 1}},
        {'check', 'target.off', target('u', 1), {eq = 'none'}},
        {'weapon', 'u', 1, true},
        {'till', on('u', 1, 't'), 3, as = 'engaged', upto = 60},
    }})

DT.Scene({name = 'ar10-directfire-no-weapon', trace = {'u'}, budget = 160,
    case = C .. 'With no weapon that can hit its target, a DIRECTFIRE unit\'s attack never engages: it closes on the target',
    units = {{'u', 'dtar_t30_air', 1, 0, 0}, {'t', 'dtar_target', 2, 40, 0}},
    steps = {
        {'attack', 'u', 't'},
        {'wait', 120},
        {'check', 'queue', qlen('u'), {ge = 1}},
        {'check', 'apart', apart('u', 't'), {lt = 10}},
        {'check', 'target', target('u', 1), {eq = 'none'}},
    }})

for _, each in {false, true} do
    local auto = each
    DT.Scene({name = 'ar11-auto-initiate-' .. (auto and 'on' or 'off'),
        case = C .. 'While its unit attacks a target it can\'t hit, an AutoInitiateAttackCommand weapon takes no other until the target is dying, another weapon does',
        units = {{'u', auto and 'dtar_auto' or 'dtar_noauto', 1, 0, 0}, {'t', 'dtar_target', 2, 5, 0},
                 {'p', 'dtar_air', 2, 50, -20}},
        steps = {
            {'attack', 'u', 't'},
            {'till', on('u', 2, 't'), 10, as = 'gun.takes', upto = 60},
            {'wait', 30},
            {'warp', 'p', 0, 10, keep_y = true},
            {'wait', 10},
            {'check', 'aa.target', target('u', 1), auto and {ne = 'p'} or {eq = 'p'}},
            {'kill', 't'},
            {'till', on('u', 1, 'p'), 2, as = 'aa.takes', upto = 30},
        }})
end

DT.Scene({name = 'ar12-looks-again', trace = {'u'},
    case = C .. 'A weapon on its attack\'s target looks again the tick the target leaves its reach',
    units = {{'u', 'dtar_t10', 1, 0, 0}, {'t', 'dtar_target', 2, 5, 0}, {'o', 'dtar_target', 2, 50, -20}},
    steps = {
        {'till', on('u', 1, 't'), 60, as = 'takes'},
        {'attack', 'u', 't'},
        {'wait', 3},
        {'warp', 't', 50, 20},
        {'warp', 'o', 0, 6},
        {'till', on('u', 1, 'o'), 1, as = 'takes.other'},
    }})

for _, each in {false, true} do
    local ground = each
    local function on_it(S)
        local t = S:target('u', 1)
        if ground then
            return string.sub(t, 1, 7) == 'ground@'
        end
        return t == 't'
    end
    local steps = {
        ground and {'attack_ground', 'u', 5, 0} or {'attack', 'u', 't'},
        {'till', on_it, 10, as = 'takes', upto = 60},
        {'warp', 'u', -20, 0},
        {'watch', 'kept', on_it, 12, 'count', {eq = 12}},
    }
    if not ground then
        table.insert(steps, {'run', function(S)
            local x = S:xz('u')
            Warp(S:u('o'), S:at(x, 6))
        end})
        table.insert(steps, {'till', on('u', 1, 'o'), 5, as = 'takes.other', upto = 60})
    end
    DT.Scene({name = 'ar13-keeps-out-of-reach-' .. (ground and 'ground' or 'unit'), trace = {'u'},
        case = C .. 'A weapon keeps its attack\'s target out of its reach until it finds another enemy',
        units = {{'u', 'dtar_t10_c5', 1, 0, 0}, {'t', 'dtar_target', 2, 5, 0}, {'o', 'dtar_target', 2, 50, -20}},
        steps = steps})
end

for _, g in {false, true} do
    for _, f in {false, true} do
        local ground, from_start = g, f
        local steps = {ground and {'attack_ground', 'u', from_start and 30 or 5, 0} or {'attack', 'u', 't'}}
        if not from_start then
            table.insert(steps, {'wait', 5})
            table.insert(steps, {'check', 'queue', qlen('u'), {ge = 1}})
            table.insert(steps, {'warp', 'u', -20, 0})
        end
        table.insert(steps, {'till', empty('u'), 2, as = 'ends', upto = 30})
        table.insert(steps, {'check', 'target', target('u', 1), {eq = 'none'}})
        DT.Scene({name = 'ar14-structure-ends-' .. (ground and 'ground' or 'unit') .. '-' .. (from_start and 'start' or 'later'),
            case = C .. 'A structure\'s attack ends once its weapon has no solution for the target, from the start or as the target leaves its reach',
            units = {{'u', 'dtar_pd10', 1, 0, 0}, {'t', 'dtar_target', 2, from_start and 30 or 5, 0}},
            steps = steps})
    end
end

DT.Scene({name = 'ar15-start-drops-targets',
    case = C .. 'An attack\'s start drops its unit\'s weapons\' targets, their scripts told, and they look again at once',
    units = {{'u', 'dtar_t10', 1, 0, 0, listen = {1}}, {'t1', 'dtar_target', 2, 0, 5}, {'t2', 'dtar_target', 2, 6, 0}},
    steps = {
        {'till', function(S) return S:target('u', 1) ~= 'none' end, 60, as = 'takes'},
        {'check', 'target', target('u', 1), {eq = 't1'}},
        {'check', 'heard.first', heard('u', 1), {eq = 'got '}},
        {'attack', 'u', 't2'},
        {'till', on('u', 1, 't2'), 3, as = 'takes.ordered'},
        {'check', 'heard.after', heard('u', 1), {eq = 'got lost got '}},
    }})

DT.Scene({name = 'ar16-structure-out-of-reach',
    case = C .. 'A structure\'s gun takes its attack\'s target out of reach at once, and drops it as the attack ends',
    units = {{'u', 'dtar_pd10', 1, 0, 0, listen = {1}}, {'t', 'dtar_target', 2, 30, 0}},
    steps = {
        {'attack', 'u', 't'},
        {'till', empty('u'), 2, as = 'ends', upto = 30},
        {'check', 'heard', heard('u', 1), {eq = 'got lost '}},
    }})

for _, each in {false, true} do
    local moved = each
    local steps = {{'attack', 'u', 't'}, {'wait', 1}}
    if moved then
        table.insert(steps, {'warp', 't', 48, 0})
    end
    table.insert(steps, {'wait', 1})
    table.insert(steps, {'kill', 't'})
    table.insert(steps, {'ends_entering', 'u', 't', nil, 10, 170, slack = 0.34})
    DT.Scene({name = 'ar17-dies-on-the-way-' .. (moved and 'moved' or 'still'), trace = {'u'}, budget = 180,
        case = C .. 'An attack on a unit that dies on the way goes on till its unit is within a weapon\'s reach of where the target was when the goal was last set',
        units = {{'u', 'dtar_t10', 1, 0, 0}, {'t', 'dtar_target', 2, 40, 0}},
        steps = steps})
end

for _, d in {false, true} do
    for _, b in {false, true} do
        local direct, before = d, b
        local steps = {{'attack', 'u', 't'}}
        if not before then
            table.insert(steps, {'wait', 2})
        end
        table.insert(steps, {'destroy', 't'})
        table.insert(steps, {'wait', 1})
        table.insert(steps, {'check', 'queue.empty', empty('u'), {eq = not direct}})
        if direct and not before then
            table.insert(steps, {'ends_entering', 'u', 't', nil, 10, 170, slack = 0.34})
        elseif direct then
            table.insert(steps, {'wait', 20})
            table.insert(steps, {'check', 'queue', qlen('u'), {ge = 1}})
            table.insert(steps, {'check', 'moved', function(S) return S:off('u', 0, 0) end, {lt = 0.01}})
        end
        DT.Scene({name = 'ar18-target-gone-' .. (direct and 'direct' or 'other') .. '-' .. (before and 'before' or 'on-the-way'),
            trace = {'u'}, budget = 180,
            case = C .. 'An attack on a unit gone, the last order, goes on for a DIRECTFIRE unit to where the target was, stays put if it was gone before the attack started, and ends at once for another unit',
            units = {{'u', direct and 'dtar_t10' or 'dtar_t10_nd', 1, 0, 0}, {'t', 'dtar_target', 2, 40, 0}},
            steps = steps})
    end
end

for _, each in {false, true} do
    local can_hit = each
    DT.Scene({name = 'ar20-sub-attacks-air-' .. (can_hit and 'can-hit' or 'cannot'), site = 'water', budget = 250,
        trace = {'u'},
        case = C .. 'A sub under water ordered to attack what its weapons can\'t hit surfaces, its order kept, if it is to surface by itself, and otherwise gives the order up',
        units = {{'u', can_hit and 'dtar_sub_air' or 'dtar_sub_surface', 1, 0, 0}},
        steps = {
            {'till', function(S) return S:layer('u') == 'Sub' end, 100, as = 'dives'},
            {'spawn', {'t', 'dtar_air', 2, 40, 0}},
            {'till', function(S) return S:layer('t') == 'Air' end, 100, as = 'target.flies'},
            {'attack', 'u', 't'},
            {'wait', 1},
            {'check', 'layer', layer('u'), {eq = 'Sub'}},
            {'check', 'attacks', function(S) return S:qlen('u') > 0 end, {eq = can_hit}},
            {'wait', 20},
            {'check', 'layer.later', layer('u'), {eq = 'Sub'}},
        }})
end

for _, each in {true, false} do
    local marked = each
    DT.Scene({name = 'ar21-order-target-dnt-' .. (marked and 'marked' or 'unmarked'),
        case = C .. 'An attack order\'s target marked DoNotTarget is taken, kept and fired at',
        units = {{'u', 'dtar_t10', 1, 0, 0, listen = {1}}, {'t', 'dtar_target', 2, 5, 0}},
        steps = {
            {'dnt', 't', marked},
            {'attack', 'u', 't'},
            {'till', on('u', 1, 't'), 5, as = 'takes', upto = 60},
            {'till', function(S) return S:fired('u', 1) > 0 end, 60, as = 'fires'},
            {'check', 'target', target('u', 1), {eq = 't'}},
        }})
end

for _, m in {true, false} do
    for _, r in {true, false} do
        local marked, recheck = m, r
        local function taken(S)
            return S.taken
        end
        DT.Scene({name = 'ar22-search-dnt-' .. (marked and 'marked' or 'unmarked') .. '-' .. (recheck and 'recheck' or 'once'),
            trace = {'u'},
            case = C .. 'A search for a target passes over a unit marked DoNotTarget, and a weapon that doesn\'t search again keeps one marked since it took it',
            units = {{'u', recheck and 'dtar_t10_c1' or 'dtar_t10_c1_once', 1, 0, 0}, {'near', 'dtar_target', 2, 3, 0},
                     {'far', 'dtar_target', 2, 8, 0}},
            steps = {
                {'dnt', 'near', marked},
                {'till', function(S) return S:target('u', 1) ~= 'none' end, 60, as = 'takes'},
                {'run', function(S) S.taken = S:target('u', 1) end},
                {'check', 'target', target('u', 1), marked and {eq = 'far'} or {ne = 'none'}},
                {'dnt', 'far', true},
                {'dnt', 'near', true},
                {'wait', 5},
                {'check', 'keeps.marked', function(S) return S:target('u', 1) == taken(S) end, {eq = not recheck}},
            }})
    end
end

DT.Scene({name = 'ar24-is-unit-state-dnt', case = C .. 'IsUnitState reports the DoNotTarget SetDoNotTarget sets, not a unit\'s death',
    units = {{'t', 'dtar_target', 2, 0, 0}},
    steps = {
        {'check', 'state.0', state('t', 'DoNotTarget'), {eq = false}},
        {'dnt', 't', true},
        {'check', 'state.marked', state('t', 'DoNotTarget'), {eq = true}},
        {'dnt', 't', false},
        {'check', 'state.unmarked', state('t', 'DoNotTarget'), {eq = false}},
        {'kill', 't'},
        {'check', 'state.dying', state('t', 'DoNotTarget'), {eq = false}},
        {'dnt', 't', true},
        {'check', 'state.dying.marked', state('t', 'DoNotTarget'), {eq = true}},
    }})

local function energy(S)
    S.brain:GiveStorage('ENERGY', 100000)
    S.brain:GiveResource('ENERGY', 100000)
end

local function oc_head(S)
    return S:qlen('u') == 2 and S:state('u', 'Attacking')
end

for _, near in {true, false} do
    DT.Scene({name = 'ar25-overcharge-' .. (near and 'near' or 'far'), budget = 250,
        case = C .. 'An OverCharge switches its weapon on as its order starts, and once it has fired holds 9 ticks, then switches it off and lets the next order start',
        units = {{'u', 'uel0001', 1, 0, 0, listen = {'OverCharge'}}, {'t', 'dtar_target', 2, near and 6 or 40, 0}},
        steps = {
            {'run', energy},
            {'weapon', 'u', 'RightZephyr', false},
            {'overcharge', 'u', 't'},
            {'move', 'u', 0, 20},
            {'wait', 1},
            {'check', 'switch', heard('u', 'OverCharge', 'switch'), {eq = 'on '}},
            {'check', 'attacking', state('u', 'Attacking'), {eq = true}},
            {'till', function(S) return S:fired('u', 'OverCharge') > 0 end, 300, as = 'fires'},
            {'watch', 'held', oc_head, 8, 'count', {eq = 8}},
            {'wait', 1},
            {'check', 'queue', qlen('u'), {eq = 1}},
            {'check', 'attacking.after', state('u', 'Attacking'), {eq = false}},
            {'check', 'switch.after', heard('u', 'OverCharge', 'switch'), {match = '^on .*off $'}},
        }})
end

DT.Scene({name = 'ar26-overcharge-ally', case = C .. 'An OverCharge on an ally makes no task: the order goes, its weapon left off',
    units = {{'u', 'uel0001', 1, 0, 0, listen = {'OverCharge'}}, {'f', 'dtar_target', 1, 6, 0}},
    steps = {
        {'run', energy},
        {'overcharge', 'u', 'f'},
        {'wait', 1},
        {'check', 'queue', qlen('u'), {eq = 0}},
        {'check', 'switch', heard('u', 'OverCharge', 'switch'), {eq = ''}},
        {'check', 'attacking', state('u', 'Attacking'), {eq = false}},
    }})
