DT.Blueprint('dtcr_pod', {chassis = 'air', add = {'POD'},
    set = {General = {CommandCaps = {RULEUCC_Move = true, RULEUCC_Reclaim = true, RULEUCC_Capture = true,
        RULEUCC_Repair = true}}, Economy = {BuildRate = 10, BuildableCategory = {'BUILTBYTIER1ENGINEER UEF'}}}})
DT.Blueprint('dtcr_builder', {chassis = 'land',
    set = {Economy = {BuildRate = 10, BuildableCategory = {'BUILTBYTIER1ENGINEER UEF'}}}})
DT.Blueprint('dtcr_drone', {chassis = 'air', add = {'POD', 'RECLAIM', 'CAPTURE', 'REPAIR'},
    set = {General = {CommandCaps = {RULEUCC_Move = true, RULEUCC_Reclaim = true, RULEUCC_Capture = true,
        RULEUCC_Repair = true}}}})

local C = 'test_command_routing.cpp: '

local function qlen(a)
    return function(S) return S:qlen(a) end
end
local function moving(a)
    return function(S) return S:off(a, 0, 0) > 0.1 end
end
local function guarding(a)
    return function(S) return S:label_of(S:u(a):GetGuardedUnit()) end
end
local function block(a, on)
    return {'run', function(S) S:u(a):SetBlockCommandQueue(on) end}
end
local function stop(a)
    return {'run', function(S) IssueStop({S:u(a)}) end}
end

DT.Scene({name = 'cr01-script-order-at-once',
    case = C .. 'route_command applies an AI or script order directly in single-player',
    units = {{'u', 'uel0201', 1, 0, 0}},
    steps = {
        {'move', 'u', 30, 0},
        {'check', 'queued', qlen('u'), {eq = 1}},
    }})

DT.Scene({name = 'cr06-stop-waits-behind',
    case = C .. 'A Stop given without clearing waits behind the orders before it',
    units = {{'u', 'uel0201', 1, 0, 0}},
    steps = {
        {'move', 'u', 40, 0},
        stop('u'),
        {'check', 'queued', qlen('u'), {eq = 2}},
        {'till', moving('u'), 40, as = 'moves'},
        {'check', 'queued.moving', qlen('u'), {eq = 2}},
    }})

DT.Scene({name = 'cr07-stop-at-head',
    case = C .. 'A Stop at the head leaves the orders after it',
    units = {{'u', 'uel0201', 1, 0, 0}},
    steps = {
        stop('u'),
        {'move', 'u', 40, 0},
        {'check', 'queued', qlen('u'), {eq = 2}},
        {'wait', 1},
        {'check', 'queued.after', qlen('u'), {eq = 1}},
        {'till', moving('u'), 40, as = 'moves'},
    }})

DT.Scene({name = 'cr08-blocked-starts-none',
    case = C .. 'A blocked command queue starts none of its orders',
    units = {{'u', 'uel0201', 1, 0, 0}},
    steps = {
        block('u', true),
        stop('u'),
        {'move', 'u', 40, 0},
        {'wait', 3},
        {'check', 'queued', qlen('u'), {eq = 2}},
        {'check', 'still', function(S) return S:off('u', 0, 0) end, {lt = 0.01}},
        block('u', false),
        {'wait', 1},
        {'check', 'queued.unblocked', qlen('u'), {eq = 1}},
        {'till', moving('u'), 40, as = 'moves'},
    }})

DT.Scene({name = 'cr09-under-way-blocked',
    case = C .. 'An order under way goes on while the queue is blocked',
    units = {{'u', 'uel0201', 1, 0, 0}},
    steps = {
        {'move', 'u', 60, 0},
        {'till', moving('u'), 40, as = 'moves'},
        block('u', true),
        {'run', function(S) S.was = S:off('u', 0, 0) end},
        {'wait', 5},
        {'check', 'goes.on', function(S) return S:off('u', 0, 0) - S.was end, {gt = 0.5}},
    }})

DT.Scene({name = 'cr12-guard-leaves-out',
    case = C .. 'A Guard order leaves out the units Moho\'s issue does',
    units = {{'f1', 'ueb0101', 1, 0, 0}, {'f2', 'ueb0101', 1, 15, 0}, {'f3', 'ueb0101', 1, 30, 0},
             {'eng', 'uel0105', 1, 0, 15}, {'tank', 'uel0201', 1, 10, 15}, {'wall', 'ueb5101', 1, 20, 15}},
    steps = {
        {'run', function(S) IssueFactoryAssist({S:u('f1')}, S:u('f1')) end},
        {'check', 'itself', qlen('f1'), {eq = 0}},
        {'run', function(S) IssueFactoryAssist({S:u('f1'), S:u('f2')}, S:u('f1')) end},
        {'check', 'list.target', qlen('f1'), {eq = 0}},
        {'check', 'list.other', qlen('f2'), {eq = 1}},
        {'wait', 1},
        {'check', 'guards', guarding('f2'), {eq = 'f1'}},
        {'check', 'target.guards', guarding('f1'), {eq = 'none'}},
        {'run', function(S) IssueFactoryAssist({S:u('f1')}, S:u('f2')) end},
        {'check', 'its.guard', qlen('f1'), {eq = 0}},
        {'run', function(S) IssueFactoryAssist({S:u('f1')}, S:u('tank')) end},
        {'check', 'factory.tank', qlen('f1'), {eq = 0}},
        {'run', function(S) IssueGuard({S:u('eng')}, S:u('f1')) end},
        {'check', 'engineer.factory', qlen('eng'), {eq = 1}},
        {'wait', 1},
        {'check', 'engineer.guards', guarding('eng'), {eq = 'f1'}},
        {'run', function(S) IssueGuard({S:u('wall')}, S:u('tank')) end},
        {'check', 'no.cap', qlen('wall'), {eq = 0}},
        {'run', function(S) IssueGuard({S:u('tank')}, S:at(30, 20)) end},
        {'check', 'place.mobile', qlen('tank'), {eq = 1}},
        {'run', function(S) IssueGuard({S:u('f3')}, S:at(30, 20)) end},
        {'check', 'place.factory', qlen('f3'), {eq = 0}},
    }})

DT.Scene({name = 'cr13-category-orders',
    case = C .. 'A reclaim, capture, repair or build goes only to a unit of its category',
    units = {{'pod', 'dtcr_pod', 1, 0, 0}, {'drone', 'dtcr_drone', 1, 0, 10}, {'tank', 'dtcr_builder', 1, 10, 0},
             {'fatboy', 'uel0401', 1, 30, 0}, {'mine', 'uel0201', 1, 10, 10}, {'foe', 'uel0201', 2, 15, 15}},
    steps = {
        {'run', function(S) IssueCapture({S:u('pod')}, S:u('foe')) end},
        {'check', 'pod.capture', qlen('pod'), {eq = 0}},
        {'run', function(S) IssueReclaim({S:u('pod')}, S:u('mine')) end},
        {'check', 'pod.reclaim', qlen('pod'), {eq = 0}},
        {'run', function(S) IssueRepair({S:u('pod')}, S:u('mine')) end},
        {'check', 'pod.repair', qlen('pod'), {eq = 0}},
        {'run', function(S) IssueBuildMobile({S:u('pod')}, S:at(-20, 15), 'ueb1101', {}) end},
        {'check', 'pod.build', qlen('pod'), {eq = 1}},
        {'run', function(S) IssueBuildMobile({S:u('tank')}, S:at(-20, -15), 'ueb1101', {}) end},
        {'check', 'tank.build', qlen('tank'), {eq = 0}},
        {'run', function(S) IssueBuildFactory({S:u('tank')}, 'uel0201', 1) end},
        {'check', 'tank.factory', qlen('tank'), {eq = 0}},
        {'run', function(S) IssueBuildFactory({S:u('fatboy')}, 'uel0201', 1) end},
        {'check', 'mobile.factory', qlen('fatboy'), {eq = 1}},
        {'run', function(S) IssueCapture({S:u('drone')}, S:u('foe')) end},
        {'check', 'drone.capture', qlen('drone'), {eq = 1}},
    }})

DT.Blueprint('dtcr_immobile', {chassis = 'structure', set = {General = {CommandCaps = {RULEUCC_Move = true,
    RULEUCC_Patrol = true}}}})

DT.Scene({name = 'cr11-immobile-no-move',
    case = C .. 'A move, patrol or attack-move goes to no immobile unit',
    units = {{'u', 'dtcr_immobile', 1, 0, 0}},
    steps = {
        {'check', 'can.move', function(S) return S:u('u'):TestCommandCaps('RULEUCC_Move') end, {eq = true}},
        {'run', function(S)
            IssueMove({S:u('u')}, S:at(30, 0))
            IssuePatrol({S:u('u')}, S:at(30, 0))
            IssueAggressiveMove({S:u('u')}, S:at(30, 0))
        end},
        {'check', 'queued', qlen('u'), {eq = 0}},
    }})
