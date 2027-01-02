DT.Blueprint('dtso_init', {chassis = 'land', set = {ScriptModule = '/lua/dualtest/orders/classes.lua',
    ScriptClass = 'DTOrdersInit'}})

local C = 'test_script_object.cpp: '

local function all(checks)
    return function(S)
        for _, c in checks do
            local ok, r = pcall(c[2], S)
            if not ok then
                return c[1] .. ': ' .. tostring(r)
            end
            if not r then
                return c[1]
            end
        end
        return 'ok'
    end
end
local function err_of(f)
    return function(S)
        local ok, e = pcall(f, S)
        if ok then
            return 'ran'
        end
        return tostring(e)
    end
end

DT.Scene({name = 'sob01-class-init',
    case = C .. 'A unit\'s script class makes its object, running __init',
    units = {{'u', 'dtso_init', 1, 0, 0}},
    steps = {
        {'check', 'object', all({
            {'not an instance of its class', function(S)
                return getmetatable(S:u('u')) == import('/lua/dualtest/orders/classes.lua').DTOrdersInit
            end},
            {'its __init ran once', function(S) return S:u('u').inits == 1 end},
            {'its __post_init ran once', function(S) return S:u('u').post_inits == 1 end},
            {'no C++ unit behind it', function(S) return rawget(S:u('u'), '_c_object') ~= nil end},
            {'not the object the sim hands out', function(S)
                return GetEntityById(S:u('u'):GetEntityId()) == S:u('u')
            end},
        }), {eq = 'ok'}},
    }})

DT.Scene({name = 'sob04-is-destroyed',
    case = C .. 'IsDestroyed reads each kind of script object, as Moho\'s',
    units = {{'u', 'uel0201', 1, 0, 0}},
    steps = {
        {'run', function(S)
            S.weapon = S:u('u'):GetWeapon(1)
            S.other = CreateRotator(S:u('u'), 0, 'y')
        end},
        {'check', 'live', all({
            {'no C object', function() return IsDestroyed(nil) and IsDestroyed(1) and IsDestroyed({}) end},
            {'a live unit', function(S) return not IsDestroyed(S:u('u')) end},
            {'a live unit\'s weapon', function(S) return not IsDestroyed(S.weapon) end},
            {'a live object', function(S) return not IsDestroyed(S.other) end},
        }), {eq = 'ok'}},
        {'run', function(S)
            S.other:Destroy()
            S:u('u'):Destroy()
        end},
        {'check', 'queued', all({
            {'an object destroyed', function(S) return IsDestroyed(S.other) end},
            {'a unit its deletion queue holds', function(S) return not IsDestroyed(S:u('u')) end},
            {'the weapon of a unit its deletion queue holds', function(S) return not IsDestroyed(S.weapon) end},
        }), {eq = 'ok'}},
        {'wait', 1},
        {'check', 'gone', all({
            {'a destroyed unit', function(S) return IsDestroyed(S:u('u')) end},
            {'a destroyed unit\'s weapon', function(S) return IsDestroyed(S.weapon) end},
        }), {eq = 'ok'}},
    }})

DT.Scene({name = 'sob05-destroyed-id',
    case = C .. 'A destroyed unit gives its id until its tick ends, then GetEntityId raises',
    units = {{'u', 'uel0201', 1, 0, 0}},
    steps = {
        {'run', function(S)
            S.id = S:u('u'):GetEntityId()
            S:u('u'):Destroy()
        end},
        {'check', 'id.same.tick', function(S) return S:u('u'):GetEntityId() == S.id end, {eq = true}},
        {'wait', 1},
        {'check', 'id.after', err_of(function(S) return S:u('u'):GetEntityId() end),
            {match = 'Game object has been destroyed'}},
    }})

local function raises(text, f)
    return {text, function(S)
        local ok, e = pcall(f, S)
        return not ok and string.find(tostring(e), text, 1, true) ~= nil
    end}
end
local function none(t)
    return t.Type == 'None' and t.Entity == nil and t.Position == nil
end

DT.Scene({name = 'sob09-ai-target',
    case = C .. 'AITarget makes Moho\'s target table of an entity, a point or nothing',
    units = {{'u', 'uel0201', 1, 0, 0}},
    steps = {
        {'run', function(S) S.other = S.brain:MakePlatoon('', '') end},
        {'check', 'targets', all({
            {'an entity', function(S)
                local t = AITarget(S:u('u'))
                return t.Type == 'Entity' and rawequal(t.Entity, S:u('u')) and t.Position == nil
            end},
            {'a point', function()
                local t = AITarget({1, 2.5, -3})
                return t.Type == 'Ground' and t.Entity == nil and t.Position[1] == 1 and t.Position[2] == 2.5
                    and t.Position[3] == -3 and t.Position.x == 1 and t.Position.z == -3
            end},
            {'nothing', function() return none(AITarget()) end},
            {'nil', function() return none(AITarget(nil)) end},
            {'a number', function() return none(AITarget(7)) end},
            {'a string', function() return none(AITarget('u')) end},
            {'a boolean', function() return none(AITarget(true)) end},
            raises('Create a target object\n  expected between 0 and 1 args, but got 2',
                function(S) return AITarget(S:u('u'), S:u('u')) end),
            raises('get as number expected but got nil', function() return AITarget({1, 2}) end),
            raises('get as number expected but got string', function() return AITarget({'1', 2, 3}) end),
            raises('get as number expected but got nil', function(S) return AITarget(S.other) end),
        }), {eq = 'ok'}},
        {'run', function(S) S:u('u'):Destroy() end},
        {'check', 'queued', function(S)
            local t = AITarget(S:u('u'))
            return t.Type == 'Entity' and rawequal(t.Entity, S:u('u'))
        end, {eq = true}},
        {'wait', 1},
        {'check', 'gone', all({
            raises('get as number expected but got nil', function(S) return AITarget(S:u('u')) end),
        }), {eq = 'ok'}},
    },
    after = function(S)
        if S.other and S.brain:PlatoonExists(S.other) then
            S.brain:DisbandPlatoon(S.other)
        end
    end})
