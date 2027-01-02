local C = 'test_transport_unload.cpp: '

DT.Blueprint('dtmt_cargo_a', {chassis = 'land', weapons = {}, add = {'DTMTCARGOA'}})
DT.Blueprint('dtmt_cargo_b', {chassis = 'land', weapons = {}, add = {'DTMTCARGOB'}})

local function aboard(label)
    return function(S)
        if S:gone(label) then
            return 'gone'
        end
        return S:state(label, 'Attached')
    end
end

local function cargo(S)
    local names = {}
    for _, u in S:u('t'):GetCargo() or {} do
        table.insert(names, S:label_of(u))
    end
    table.sort(names)
    return table.concat(names, ',')
end

local function loaded(S)
    return table.getn(S:u('t'):GetCargo() or {}) == 2 and S:qlen('t') == 0
end

local ferry = {{'t', 'uea0107', 1, 0, 0}, {'a', 'dtmt_cargo_a', 1, 6, -3}, {'b', 'dtmt_cargo_b', 1, 6, 3}}

local function load_both()
    return {
        {'run', function(S) IssueTransportLoad({S:u('a'), S:u('b')}, S:u('t')) end},
        {'till', loaded, 250, as = 'loads', expect = {ge = 0}},
        {'check', 'cargo', cargo, {eq = 'a,b'}},
    }
end

local function scene(def)
    local steps = load_both()
    for _, st in def.steps do
        table.insert(steps, st)
    end
    def.steps = steps
    def.units = ferry
    def.budget = 450
    DT.Scene(def)
end

scene({name = 'tu01-specific-drops-its-cargo',
    case = C .. 'A specific unload drops only its cargo',
    steps = {
        {'run', function(S) IssueTransportUnloadSpecific({S:u('t')}, categories.DTMTCARGOB, S:at(20, 0)) end},
        {'till', function(S) return S:qlen('t') == 0 end, 150, as = 'unloads', expect = {ge = 0}},
        {'check', 'b.aboard', aboard('b'), {eq = false}},
        {'check', 'a.aboard', aboard('a'), {eq = true}},
        {'check', 'cargo', cargo, {eq = 'a'}},
    }})

scene({name = 'tu02-unload-drops-all',
    case = C .. 'An unload without a cargo list drops all of it',
    steps = {
        {'run', function(S) IssueTransportUnload({S:u('t')}, S:at(20, 0)) end},
        {'till', function(S) return S:qlen('t') == 0 end, 150, as = 'unloads', expect = {ge = 0}},
        {'check', 'a.aboard', aboard('a'), {eq = false}},
        {'check', 'b.aboard', aboard('b'), {eq = false}},
        {'check', 'cargo', cargo, {eq = ''}},
    }})

for _, each in {'kill', 'detach'} do
    local how = each
    scene({name = 'tu03-specific-cargo-gone-' .. how,
        case = C .. 'A specific unload whose cargo has gone ends at once',
        steps = {
            {'run', function(S)
                IssueTransportUnloadSpecific({S:u('t')}, categories.DTMTCARGOB, S:at(20, 0))
                if how == 'kill' then
                    S:u('b'):Kill()
                else
                    S:u('b'):DetachFrom()
                end
            end},
            {'check', 'ordered', function(S) return S:qlen('t') end, {eq = 1}},
            {'till', function(S) return S:qlen('t') == 0 end, 1, as = 'ends', upto = 120},
            {'check', 'a.aboard', aboard('a'), {eq = true}},
            {'check', 'cargo', cargo, {eq = 'a'}},
        }})
end
