local C = 'test_army_args.cpp: '

local function err_of(f)
    return function(S)
        local ok, e = pcall(f, S)
        if ok then
            return 'ran'
        end
        return tostring(e)
    end
end
local function armies()
    return table.getn(ListArmies())
end

DT.Scene({name = 'aa04-change-army-errors',
    case = C .. 'ChangeUnitArmy raises Moho\'s error for an army that isn\'t there',
    units = {{'tank', 'uel0201', 1, 0, 0}},
    steps = {
        {'check', 'unknown', err_of(function(S) ChangeUnitArmy(S:u('tank'), 'NOSUCH') end),
            {match = 'Unknown army: NOSUCH'}},
        {'check', 'past', function(S)
            local e = err_of(function(T) ChangeUnitArmy(T:u('tank'), armies() + 1) end)(S)
            return string.find(e, 'Invalid army ' .. armies(), 1, true) ~= nil
        end, {eq = true}},
        {'check', 'zero', err_of(function(S) ChangeUnitArmy(S:u('tank'), 0) end),
            {match = 'Invalid army 0%. %(Use a 1%-based index%)'}},
        {'check', 'nil', err_of(function(S) ChangeUnitArmy(S:u('tank'), nil) end),
            {match = 'Unexpected type for army object'}},
    }})

local function create(call, army)
    return function(S)
        local p = S:at(10, 0)
        if call == 'CreateUnit' then
            return CreateUnit('uel0201', army, p[1], p[2], p[3], 0, 0, 0, 1)
        end
        return CreateUnit2('uel0201', army, 'Land', p[1], p[3], 0)
    end
end

for _, each in {'CreateUnit', 'CreateUnit2'} do
    local call = each
    DT.Scene({name = 'aa05-' .. string.lower(call) .. '-army-index',
        case = C .. 'CreateUnit and CreateUnit2 take their army as a 1-based number',
        steps = {
            {'check', 'name', err_of(create(call, 'ARMY_1')), {match = 'attempt to use as integer a string value'}},
            {'check', 'nil', err_of(create(call, nil)), {match = 'attempt to use as integer a nil value'}},
            {'check', 'zero', function(S)
                local e = err_of(create(call, 0))(S)
                return string.find(e, 'Invalid army index; must be >= 1 and < ' .. armies() .. ' but got 0.',
                    1, true) ~= nil
            end, {eq = true}},
            {'check', 'past', function(S)
                local e = err_of(create(call, armies() + 1))(S)
                return string.find(e, 'Invalid army index; must be >= 1 and < ' .. armies() .. ' but got '
                    .. (armies() + 1) .. '.', 1, true) ~= nil
            end, {eq = true}},
            {'check', 'made', function(S)
                local u = create(call, S.armies[2])(S)
                local made = u ~= nil and u:GetArmy() == S.armies[2]
                if u then
                    u:Destroy()
                end
                return made
            end, {eq = true}},
        }})
end

local function place(call, army)
    return function(S)
        local h
        if call == 'CreateDecal' then
            h = CreateDecal(S:at(0, 0), 0, 'a.dds', '', 'Albedo', 2, 2, 100, 10, army, 0)
        else
            h = CreateSplat(S:at(0, 0), 0, 'a.dds', 2, 2, 100, 10, army, 0)
        end
        if h then
            h:Destroy()
        end
    end
end

for _, each in {'CreateDecal', 'CreateSplat'} do
    local call = each
    DT.Scene({name = 'aa06-' .. string.lower(call) .. '-army',
        case = C .. 'A decal\'s or a splat\'s army reads as Moho\'s ARMY_IndexFromLuaState',
        steps = {
            {'check', 'unknown', err_of(place(call, 'NOSUCH')), {match = 'Unknown army: NOSUCH'}},
            {'check', 'zero', err_of(place(call, 0)), {match = 'Invalid army 0, %(Use a 1%-based index%)'}},
            {'check', 'taken', function(S)
                local out = {}
                for _, army in {-1, armies() + 1, 'nil', {}, 1, 'ARMY_2'} do
                    local a = army
                    if a == 'nil' then
                        a = nil
                    end
                    table.insert(out, err_of(place(call, a))(S))
                end
                return table.concat(out, ',')
            end, {eq = 'ran,ran,ran,ran,ran,ran'}},
        }})
end

local function requesting(k)
    return function(S) return tostring(GetArmyBrain(S.armies[k]).RequestingAlliedVictory) end
end

DT.Scene({name = 'aa07-allied-victory',
    case = C .. 'SetAlliedVictory sets the army brain\'s RequestingAlliedVictory, as Moho\'s',
    steps = {
        {'run', function(S)
            S.was = {GetArmyBrain(S.armies[1]).RequestingAlliedVictory,
                GetArmyBrain(S.armies[2]).RequestingAlliedVictory}
        end},
        {'check', 'set', err_of(function(S) SetAlliedVictory(S.armies[2], true) end), {eq = 'ran'}},
        {'check', 'set.true', requesting(2), {eq = 'true'}},
        {'check', 'other', function(S) return requesting(1)(S) == tostring(S.was[1]) end, {eq = true}},
        {'check', 'unset', err_of(function(S) SetAlliedVictory(S.armies[2], false) end), {eq = 'ran'}},
        {'check', 'set.false', requesting(2), {eq = 'false'}},
        {'check', 'nil', err_of(function(S) SetAlliedVictory(S.armies[1], nil) end), {eq = 'ran'}},
        {'check', 'set.nil', requesting(1), {eq = 'false'}},
        {'check', 'one.arg', err_of(function(S) SetAlliedVictory(S.armies[1]) end),
            {match = 'SetAlliedVictory%(army,bool%)\n  expected 2 args, but got 1'}},
        {'check', 'number', err_of(function(S) SetAlliedVictory(S.armies[1], 1) end),
            {match = 'attempt to use as boolean a number value'}},
    },
    after = function(S)
        GetArmyBrain(S.armies[1]).RequestingAlliedVictory = S.was[1]
        GetArmyBrain(S.armies[2]).RequestingAlliedVictory = S.was[2]
    end})
