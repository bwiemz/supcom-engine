local C = 'test_issue_checks.cpp: '

local function qlen(a)
    return function(S) return S:qlen(a) end
end
local function dive(a)
    return {'run', function(S) IssueDive({S:u(a)}) end}
end
local function can_dive(a)
    return {'run', function(S) S:u(a):AddCommandCap('RULEUCC_Dive') end}
end

DT.Scene({name = 'ic04-dive-water', site = 'water',
    case = C .. 'Only a surfacing sub takes a Dive',
    units = {{'sub', 'ues0203', 1, 0, 0}, {'ship', 'ues0103', 1, 20, 0}},
    steps = {
        can_dive('ship'),
        dive('sub'),
        {'check', 'sub', qlen('sub'), {eq = 1}},
        dive('ship'),
        {'check', 'ship', qlen('ship'), {eq = 0}},
    }})

DT.Scene({name = 'ic04-dive-land',
    case = C .. 'Only a surfacing sub takes a Dive',
    units = {{'tank', 'uel0201', 1, 0, 0}, {'plane', 'uea0101', 1, 20, 0}},
    steps = {
        can_dive('tank'),
        can_dive('plane'),
        dive('tank'),
        {'check', 'tank', qlen('tank'), {eq = 0}},
        dive('plane'),
        {'check', 'plane', qlen('plane'), {eq = 0}},
    }})

DT.Scene({name = 'ic09-load-carrier-refuses',
    case = C .. 'A transport that can\'t carry the unit rejects its load',
    units = {{'pad', 'ueb5202', 1, 0, 0}, {'tank', 'uel0201', 1, 20, 0}, {'plane', 'uea0101', 1, 20, 15}},
    steps = {
        {'run', function(S) IssueTransportLoad({S:u('tank')}, S:u('pad')) end},
        {'check', 'tank', qlen('tank'), {eq = 0}},
        {'run', function(S) IssueTransportLoad({S:u('plane')}, S:u('pad')) end},
        {'check', 'plane', qlen('plane'), {eq = 1}},
    }})

local caps = {RULEUCC_Move = true, RULEUCC_Guard = true, RULEUCC_Patrol = true, RULEUCC_Reclaim = true,
    RULEUCC_Capture = true, RULEUCC_Repair = true}
DT.Blueprint('dtic_rider', {chassis = 'air', add = {'RECLAIM', 'CAPTURE', 'REPAIR'},
    set = {General = {CommandCaps = caps}}})
DT.Blueprint('dtic_pod', {chassis = 'air', add = {'POD', 'RECLAIM', 'CAPTURE', 'REPAIR'},
    set = {General = {CommandCaps = caps}}})
DT.Blueprint('dtic_transport', {chassis = 'air', add = {'TRANSPORTATION'}, set = {Transport = {StorageSlots = 4}}})
DT.Blueprint('dtic_carrier', {chassis = 'air', add = {'CARRIER'}, set = {Transport = {StorageSlots = 4}}})

local orders = {
    {'move', function(S, u) IssueMove({u}, S:at(30, 20)) end},
    {'patrol', function(S, u) IssuePatrol({u}, S:at(30, 20)) end},
    {'attack-move', function(S, u) IssueAggressiveMove({u}, S:at(30, 20)) end},
    {'guard', function(S, u) IssueGuard({u}, S:u('friend')) end},
    {'reclaim', function(S, u) IssueReclaim({u}, S:u('friend')) end},
    {'capture', function(S, u) IssueCapture({u}, S:u('enemy')) end},
    {'repair', function(S, u) IssueRepair({u}, S:u('friend')) end},
}

for _, each in {{'free', nil, false, '1111111'}, {'free-pod', nil, true, '1111111'},
                {'transport', 'dtic_transport', false, '0000000'}, {'transport-pod', 'dtic_transport', true, '1111111'},
                {'carrier', 'dtic_carrier', false, '1111000'}, {'carrier-pod', 'dtic_carrier', true, '1111111'}} do
    local row = each
    local units = {{'u', row[3] and 'dtic_pod' or 'dtic_rider', 1, 0, 0}, {'friend', 'uel0201', 1, 10, 10},
        {'enemy', 'uel0201', 2, 20, 10}}
    if row[2] then
        table.insert(units, {'holder', row[2], 1, 0, 10})
    end
    DT.Scene({name = 'ic01-carried-' .. row[1],
        case = C .. 'A carried unit takes a move or a guard only as a pod or from a carrier, and a reclaim, '
            .. 'capture or repair only as a pod',
        units = units,
        steps = {
            {'run', function(S)
                if row[2] then
                    S:u('holder'):AddUnitToStorage(S:u('u'))
                end
            end},
            {'check', 'taken', function(S)
                local taken = ''
                for _, o in orders do
                    o[2](S, S:u('u'))
                    taken = taken .. S:qlen('u')
                    IssueClearCommands({S:u('u')})
                end
                return taken
            end, {eq = row[4]}},
        }})
end
