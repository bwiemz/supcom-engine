local C = 'test_bounded_props.cpp: '
local rock = '/env/evergreen/props/rocks/rock01_prop.bp'

local function wreck(S, label, mass)
    S.props = S.props or {}
    S.made = (S.made or 0) + 1
    local x = S.ox - 30 + math.mod(S.made, 40) * 2
    local z = S.oz - 25 + math.floor(S.made / 40) * 2
    local p = CreatePropHPR(rock, x, GetTerrainHeight(x, z), z, 0, 0, 0)
    p:AddBoundedProp(mass)
    S.props[label or S.made] = p
    return p
end

local function clear(S)
    for _, p in S.props or {} do
        if not p:BeenDestroyed() then
            p:Destroy()
        end
    end
end

local function clear_wrecks(S)
    local size = ScenarioInfo.size
    for _, e in GetReclaimablesInRect(Rect(0, 0, size[1], size[2])) or {} do
        if not IsUnit(e) and not e:BeenDestroyed() and string.find(string.lower(e:GetBlueprint().BlueprintId), 'wreck') then
            e:Destroy()
        end
    end
end

local function alone()
    return {{'run', clear_wrecks}, {'wait', 60}, {'run', clear_wrecks}, {'wait', 1}}
end

local function scene(def)
    local steps = alone()
    for _, st in def.steps do
        table.insert(steps, st)
    end
    def.steps = steps
    def.units = {}
    def.solo = true
    def.budget = 80
    def.after = clear
    DT.Scene(def)
end

local function alive(label)
    return function(S) return not S.props[label]:BeenDestroyed() end
end

scene({name = 'bp01-cheapest-goes-past-1000',
    case = C .. 'AddBoundedProp destroys the cheapest wreck past 1000',
    steps = {
        {'run', function(S)
            wreck(S, 'cheap', 10.4)
            for i = 1, 998 do
                wreck(S, nil, 500)
            end
            wreck(S, 'twelve', 12)
        end},
        {'check', 'cheap.kept', alive('cheap'), {eq = true}},
        {'run', function(S) wreck(S, 'past', 300) end},
        {'check', 'cheap.kept', alive('cheap'), {eq = false}},
        {'check', 'twelve.kept', alive('twelve'), {eq = true}},
        {'check', 'past.kept', alive('past'), {eq = true}},
    }})

scene({name = 'bp02-destroyed-leaves-count',
    case = C .. 'A destroyed bounded prop leaves the count when freed',
    steps = {
        {'run', function(S)
            wreck(S, 'first', 5)
            wreck(S, 'second', 6)
            for i = 1, 998 do
                wreck(S, nil, 500)
            end
            S.props.first:Destroy()
        end},
        {'wait', 1},
        {'run', function(S) wreck(S, 'a', 900) end},
        {'check', 'second.kept', alive('second'), {eq = true}},
        {'run', function(S) wreck(S, 'b', 900) end},
        {'check', 'second.kept', alive('second'), {eq = false}},
        {'check', 'a.kept', alive('a'), {eq = true}},
    }})
