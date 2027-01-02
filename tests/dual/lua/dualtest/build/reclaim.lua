local K = setmetatable({}, {__index = function(_, k) return import('/lua/dualtest/build/kit.lua')[k] end})

local function sweep(S)
    K.sweep(S)
end

DT.Blueprint('dtbrc_target', {chassis = 'land', weapons = {}})
DT.Blueprint('dtbrc_station', {base = 'uel0105', set = {Economy = {BuildableCategory = {}}}})
DT.Blueprint('dtbrc_rebuilder', {base = 'dtbrc_station', add = {'REBUILDER'}})

local C = 'test_reclaim.cpp: '
local TREE = '/env/evergreen/props/trees/pine06_prop.bp'

local function told(S)
    return K.told(S)
end

local function forget(S)
    S.told = ''
end

local function state(label, name)
    return function(S) return S:state(label, name) end
end

local function qlen(label)
    return function(S) return S:qlen(label) end
end

local function banked(S, kind)
    return S.brain:GetArmyStat('Economy_Reclaimed_' .. kind, 0).Value
end

local function reclaimed(S, kind)
    return banked(S, kind) - (S.banked0 and S.banked0[kind] or 0)
end

local function costs(label, prop, unit, frame)
    return function(S)
        S.banked0 = S.banked0 or {Mass = banked(S, 'Mass'), Energy = banked(S, 'Energy')}
        S.units[label].GetReclaimCosts = function(self, target)
            local c = unit
            if IsProp(target) then
                c = prop
            elseif target:IsBeingBuilt() then
                c = frame or unit
            end
            if type(c) == 'function' then
                return c(S, target)
            end
            return c[1], c[2], c[3]
        end
    end
end

local UNIT = {0.5, 100, 50}
local PROP = {1, 0, 30}

local function target(label, x, z, health)
    return {'run', function(S)
        local u = S:spawn({label, 'dtbrc_target', 1, x, z})
        u:SetMaxHealth(health or 100)
        u:SetHealth(u, health or 100)
    end}
end

local function prop(key, x, z, max)
    return {'run', function(S)
        local p = CreateProp(S:at(x, z), TREE)
        p:SetMaxReclaimValues(1, 1, 30, 0)
        p:SetReclaimValues(1, 1, 30, 0)
        if max then
            p:SetMaxHealth(max)
            p:SetHealth(p, max)
        end
        S[key] = p
    end}
end

local function hear_target(label)
    return function(S)
        local u = S.units[label]
        local reclaimed_was, wreck_was = u.OnReclaimed, u.CreateWreckageProp
        u.OnReclaimed = function(self, by)
            K.note(S, 'reclaimed,')
            return reclaimed_was(self, by)
        end
        u.CreateWreckageProp = function(self, overkill)
            K.note(S, 'wreck ' .. tostring(overkill) .. ',')
            S.wreck = wreck_was(self, overkill)
            return S.wreck
        end
    end
end

local function record(n, probe)
    return {'watch', 'rows', function(S)
        S.rows = S.rows or {}
        table.insert(S.rows, probe(S))
        return 0
    end, n, 'count'}
end

local function first(S, pick)
    for i, row in S.rows do
        if pick(row) then
            return i
        end
    end
    return 0
end

local function health(label)
    return function(S)
        local u = S.units[label]
        if not u or u:BeenDestroyed() then
            return 'gone'
        end
        return u:GetHealth()
    end
end

local function fraction(key)
    return function(S)
        local e = S.units[key] or S[key]
        if not e or e:BeenDestroyed() then
            return 'gone'
        end
        return e:GetFractionComplete()
    end
end

local function reclaim(label, key)
    return {'run', function(S)
        IssueReclaim({S.units[label]}, S.units[key] or S[key])
    end}
end

local function guard(label, ward)
    return {'run', function(S) IssueGuard({S.units[label]}, S.units[ward]) end}
end

local function faf_focus(label)
    return function(S)
        local u = S.units[label]
        local was = u.OnStartReclaim
        u.OnStartReclaim = function(self, t)
            was(self, t)
            self:SetFocusEntity(t)
        end
    end
end

local function listen(label, names)
    return function(S) K.hear(S, label, names) end
end

local ENGINEER = {'e', 'uel0105', 1, 0, 0}
local HELPER = {'h', 'uel0105', 1, 3, 0}

local function worn(S)
    return {health = health('t')(S), told = told(S), mass = reclaimed(S, 'Mass'), frac = fraction('t')(S)}
end

DT.Scene({name = 'brc1-unit-worn-then-wreck', budget = 80, after = sweep,
    case = C .. 'A reclaimed unit wears down for nothing, then its wreck is reclaimed',
    units = {ENGINEER},
    steps = {
        target('t', 0, 3),
        {'run', function(S)
            costs('e', PROP, UNIT)(S)
            hear_target('t')(S)
        end},
        reclaim('e', 't'),
        {'till', function(S) return S.units.t:GetHealth() < 100 end, 20, as = 'wears'},
        record(6, worn),
        {'check', 'worn', function(S)
            local out = {}
            for i = 1, 3 do
                table.insert(out, tostring(S.rows[i].health))
            end
            return table.concat(out, ' ')
        end, {eq = '60 40 20'}},
        {'check', 'nothing.banked', function(S) return S.rows[3].mass end, {eq = 0}},
        {'check', 'told', function(S) return S.rows[4].told end, {eq = 'reclaimed,wreck 0,'}},
        {'check', 'gone', function(S) return S.rows[4].health end, {eq = 'gone'}},
        {'check', 'on.wreck', state('e', 'Reclaiming'), {eq = true}},
        {'check', 'queue', qlen('e'), {eq = 1}},
        {'till', function(S) return reclaimed(S, 'Mass') > 0 end, 20, as = 'wreck.banks'},
        {'check', 'wreck.step', function(S) return reclaimed(S, 'Mass') end, {near = 3, tol = 0.001}},
    }})

for _, each in {false, true} do
    local rebuilder = each
    DT.Scene({name = 'brc2-guard-helps-wear-down' .. (rebuilder and '-rebuilder' or ''), budget = 60, after = sweep,
        case = C .. 'A guard helps wear a reclaimed unit down and leaves the finish to the reclaimer',
        units = {ENGINEER, {'h', rebuilder and 'uel0301' or 'uel0105', 1, 3, 0}},
        steps = {
            target('t', 0, 3),
            {'run', function(S)
                costs('e', PROP, UNIT)(S)
                costs('h', PROP, UNIT)(S)
                hear_target('t')(S)
            end},
            reclaim('e', 't'),
            guard('h', 'e'),
            {'till', function(S) return told(S) ~= '' end, 40, as = 'reclaimed'},
            {'check', 'told', told, {eq = 'reclaimed,wreck 0,'}},
            {'check', 'on.wreck', state('e', 'Reclaiming'), {eq = true}},
        }})
end

DT.Scene({name = 'brc4-prop-down-second-tick', budget = 60, after = sweep,
    case = C .. 'A prop\'s reclaim takes it down from the second tick after it starts',
    units = {ENGINEER},
    steps = {
        prop('w', 0, 3),
        {'run', costs('e', PROP, UNIT)},
        reclaim('e', 'w'),
        {'till', state('e', 'Reclaiming'), 30, as = 'on.target'},
        record(4, function(S) return {frac = fraction('w')(S), mass = reclaimed(S, 'Mass')} end),
        {'check', 'down', function(S) return first(S, function(r) return r.frac < 1 end) end, {eq = 1}},
        {'check', 'bank', function(S) return S.rows[first(S, function(r) return r.mass > 0 end)].mass end,
            {near = 3, tol = 1e-4}},
    }})

DT.Scene({name = 'brc5-prop-reclaiming-ticks', budget = 60, after = sweep,
    case = C .. 'A prop\'s reclaimer is Reclaiming from its arm\'s first tick on target, and stops the tick after the prop goes',
    units = {ENGINEER},
    steps = {
        prop('w', 0, 3),
        {'run', function(S)
            costs('e', {0.8, 0, 8}, UNIT)(S)
            K.hear(S, 'e', {'OnStartReclaim', 'OnStopReclaim'})
        end},
        reclaim('e', 'w'),
        {'till', function(S) return told(S) ~= '' end, 30, as = 'starts'},
        {'check', 'told', told, {eq = 'e OnStartReclaim; '}},
        {'run', forget},
        {'till', state('e', 'Reclaiming'), 30, as = 'on.target'},
        {'check', 'work.first', function(S) return K.progress(S, 'e') end, {eq = 0}},
        record(10, function(S)
            local row = {reclaiming = S:state('e', 'Reclaiming'), work = K.progress(S, 'e'), told = told(S),
                gone = S.w:BeenDestroyed(), q = S:qlen('e'), mass = reclaimed(S, 'Mass')}
            S.told = ''
            return row
        end),
        {'check', 'work', function(S)
            local out = {}
            for i = 1, 8 do
                table.insert(out, string.format('%.3f', S.rows[i].work))
            end
            return table.concat(out, ' ')
        end, {eq = '0.125 0.250 0.375 0.500 0.625 0.750 0.875 1.000'}},
        {'check', 'gone', function(S) return first(S, function(r) return r.gone end) end, {eq = 8}},
        {'check', 'stop', function(S) return S.rows[9].told .. '|' .. tostring(S.rows[9].reclaiming) end,
            {eq = 'e OnStopReclaim; |false'}},
        {'check', 'queue', function(S) return S.rows[9].q end, {eq = 0}},
        {'check', 'banked', function(S) return S.rows[9].mass end, {near = 8, tol = 0.001}},
    }})

for _, each in {{'under-a-tick', {0.075, 7.5, 0}, 50, '7.5'}, {'two-and-a-half-ticks', {0.25, 10, 0}, 50, '4 4 2'},
                {'at-98-health', {0.1, 10, 0}, 49, '9.8'}} do
    local row = each
    DT.Scene({name = 'brc6-banks-share-' .. row[1], budget = 60, after = sweep,
        case = C .. 'A prop\'s reclaim banks the share it takes each tick, at least a tick\'s worth, of no more than its health',
        units = {ENGINEER},
        steps = {
            prop('w', 0, 3, 50),
            {'run', function(S)
                S.w:SetHealth(S.w, row[3])
                costs('e', row[2], UNIT)(S)
            end},
            reclaim('e', 'w'),
            record(40, function(S) return reclaimed(S, 'Energy') end),
            {'check', 'banked', function(S)
                local out, was = {}, 0
                for _, v in S.rows do
                    if v ~= was then
                        table.insert(out, string.format('%g', v - was))
                        was = v
                    end
                end
                return table.concat(out, ' ')
            end, {eq = row[4]}},
        }})
end

local function steps_of(S)
    local n, was = 0, 1
    for _, f in S.rows do
        local v = f == 'gone' and 0 or f
        if v ~= was then
            n = n + 1
            was = v
        end
    end
    return n
end

for _, each in {{'1-0-30', {1, 0, 30}, 10, 0, 30}, {'1.1-0-11', {1.1, 0, 11}, 11, 0, 11},
                {'3.1-31-0', {3.1, 31, 0}, 32, 31, 0}, {'0.7-7-0', {0.7, 7, 0}, 8, 7, 0}} do
    local row = each
    DT.Scene({name = 'brc7-steps-and-totals-' .. row[1], budget = 100, after = sweep,
        case = C .. 'A prop\'s reclaim steps it by a tick\'s share of the reclaim time, and the army\'s totals add each step\'s share of its costs in floats',
        units = {ENGINEER},
        steps = {
            prop('w', 0, 3),
            {'run', costs('e', row[2], UNIT)},
            reclaim('e', 'w'),
            record(60, fraction('w')),
            {'check', 'steps', steps_of, {eq = row[3]}},
            {'check', 'energy', function(S) return reclaimed(S, 'Energy') end, {near = row[4], tol = 1e-4}},
            {'check', 'mass', function(S) return reclaimed(S, 'Mass') end, {near = row[5], tol = 1e-4}},
        }})
end

DT.Scene({name = 'brc8-rate-as-it-begins', budget = 80, after = sweep,
    case = C .. 'A reclaim steps at the rate of the costs it takes in as it begins to reclaim',
    units = {ENGINEER},
    steps = {
        prop('w', 0, 3),
        {'run', function(S)
            S.seconds = 1
            costs('e', function(s) return s.seconds, 0, 10 end, UNIT)(S)
            K.hear(S, 'e', {'OnStartReclaim'})
        end},
        reclaim('e', 'w'),
        {'till', function(S) return told(S) ~= '' end, 30, as = 'starts'},
        {'run', function(S) S.seconds = 2 end},
        record(40, fraction('w')),
        {'check', 'steps', steps_of, {eq = 20}},
        {'check', 'mass', function(S) return reclaimed(S, 'Mass') end, {near = 10, tol = 1e-4}},
    }})

DT.Scene({name = 'brc9-unit-worn-by-tick-time', budget = 40, after = sweep,
    case = C .. 'A reclaimer wears a unit down by the reclaim time its script gives that tick',
    units = {ENGINEER},
    steps = {
        target('t', 0, 3),
        {'run', function(S)
            S.seconds = 1
            costs('e', PROP, function(s) return s.seconds, 100, 50 end)(S)
        end},
        reclaim('e', 't'),
        {'till', function(S) return S.units.t:GetHealth() < 100 end, 20, as = 'wears'},
        {'check', 'first', health('t'), {eq = 90}},
        {'run', function(S) S.seconds = 2 end},
        {'wait', 1},
        {'check', 'then', health('t'), {eq = 85}},
    }})

for _, each in {{'-1-energy', 'return 1, -1, 10', false}, {'-1-mass', 'return 1, 10, -1', false},
                {'no-mass', 'return 1, 0', false}, {'error', 'error', false},
                {'time-only', 'return 1', true}, {'error', 'error', true}} do
    local row = each
    local unit = row[3]
    DT.Scene({name = 'brc10-bad-costs-' .. row[1] .. (unit and '-unit' or '-prop'), budget = 40, after = sweep,
        case = C .. 'A reclaim ends and takes in nothing when its script\'s costs fail or a prop\'s are negative',
        units = {ENGINEER},
        steps = {
            unit and target('t', 0, 3) or prop('w', 0, 3),
            {'run', function(S)
                S.banked0 = {Mass = banked(S, 'Mass'), Energy = banked(S, 'Energy')}
                local answer = row[2]
                S.units.e.GetReclaimCosts = function(self, t)
                    if answer == 'error' then
                        error('no costs')
                    elseif answer == 'return 1, -1, 10' then
                        return 1, -1, 10
                    elseif answer == 'return 1, 10, -1' then
                        return 1, 10, -1
                    elseif answer == 'return 1, 0' then
                        return 1, 0
                    end
                    return 1
                end
                if not unit then
                    S.w.OnReclaimed = function(self, by) K.note(S, 'wreck reclaimed') end
                end
                IssueReclaim({S.units.e}, unit and S.units.t or S.w)
            end},
            {'wait', 25},
            {'check', 'queue', qlen('e'), {eq = 0}},
            {'check', 'reclaiming', state('e', 'Reclaiming'), {eq = false}},
            {'check', 'told', told, {eq = unit and '' or 'wreck reclaimed'}},
            {'check', 'target', function(S)
                local t = unit and S.units.t or S.w
                return tostring(t:BeenDestroyed()) .. ' ' .. t:GetFractionComplete() .. ' ' ..
                    (unit and t:GetHealth() or '-')
            end, {eq = unit and 'false 1 100' or 'false 1 -'}},
            {'check', 'banked', function(S) return reclaimed(S, 'Mass') + reclaimed(S, 'Energy') end, {eq = 0}},
        }})
end

for _, each in {false, true} do
    local faf = each
    DT.Scene({name = 'brc11-guard-helps-prop-' .. (faf and 'focus' or 'no-focus'), budget = 100, after = sweep,
        case = C .. 'A guard helps reclaim a prop only where a script makes the prop its ward\'s focus',
        units = {ENGINEER, HELPER},
        steps = {
            prop('w', 0, 3),
            {'run', function(S)
                costs('e', PROP, UNIT)(S)
                costs('h', PROP, UNIT)(S)
                if faf then
                    faf_focus('e')(S)
                end
            end},
            reclaim('e', 'w'),
            guard('h', 'e'),
            record(60, fraction('w')),
            {'check', 'steps', steps_of, faf and {lt = 10} or {eq = 10}},
            {'check', 'mass', function(S) return reclaimed(S, 'Mass') end, {near = 30, tol = 1e-3}},
        }})
end

for _, each in {'builds', 'rebuilds', 'neither'} do
    local kind = each
    local bp = kind == 'builds' and 'uel0105' or kind == 'rebuilds' and 'dtbrc_rebuilder' or 'dtbrc_station'
    DT.Scene({name = 'brc12-guard-helps-if-builder-' .. kind, budget = 40, after = sweep,
        case = C .. 'A guard helps with its ward\'s reclaim only if it has a builder: it may build, or it rebuilds',
        units = {ENGINEER, {'h', bp, 1, 3, 0}},
        steps = {
            target('t', 0, 3),
            {'run', function(S)
                costs('e', PROP, {1, 100, 50})(S)
                costs('h', PROP, {1, 100, 50})(S)
            end},
            reclaim('e', 't'),
            guard('h', 'e'),
            {'watch', 'helped', function(S) return K.focus(S, 'h') == 't' or S:state('h', 'Reclaiming') end, 20, 'count',
                kind == 'neither' and {eq = 0} or {gt = 0}},
        }})
end

DT.Scene({name = 'brc13-guard-helps-unit-then-wreck', budget = 60, after = sweep,
    case = C .. 'A guard helps reclaim a unit, then its wreck, with no focus set by a script',
    units = {ENGINEER, HELPER},
    steps = {
        target('t', 0, 3),
        {'run', function(S)
            costs('e', PROP, UNIT)(S)
            costs('h', PROP, UNIT)(S)
            hear_target('t')(S)
        end},
        reclaim('e', 't'),
        guard('h', 'e'),
        {'till', state('h', 'Reclaiming'), 20, as = 'helps.unit'},
        {'till', function(S) return S.wreck ~= nil and S:state('h', 'Reclaiming') and S.units.t:BeenDestroyed() end, 20,
            as = 'helps.wreck'},
    }})

for _, each in {'2-0-0', '2-0-30'} do
    local c = each
    DT.Scene({name = 'brc15-guard-helps-worthless-prop-' .. c, budget = 120, after = sweep,
        case = C .. 'A guard helps reclaim a prop worth nothing as one with a price',
        units = {ENGINEER, HELPER},
        steps = {
            prop('w', 0, 3),
            {'run', function(S)
                local cost = c == '2-0-0' and {2, 0, 0} or {2, 0, 30}
                costs('e', cost, UNIT)(S)
                costs('h', cost, UNIT)(S)
                faf_focus('e')(S)
            end},
            reclaim('e', 'w'),
            guard('h', 'e'),
            record(60, fraction('w')),
            {'check', 'steps', steps_of, {lt = 20}},
        }})
end

for _, each in {false, true} do
    local guard_first = each
    local units = guard_first and {HELPER, ENGINEER} or {ENGINEER, HELPER}
    DT.Scene({name = 'brc16-last-step-destroys' .. (guard_first and '-guard-first' or ''), budget = 60, after = sweep,
        case = C .. 'The guard\'s step that takes the last of a prop destroys it at once, and the guard hears OnStopReclaim the tick after, with nil',
        units = units,
        steps = {
            prop('w', 0, 3),
            {'run', function(S)
                costs('e', {1.6, 0, 30}, UNIT)(S)
                costs('h', {1.6, 0, 30}, UNIT)(S)
                faf_focus('e')(S)
                for _, who in {{'e', 'eng'}, {'h', 'guard'}} do
                    local label, name = who[1], who[2]
                    local u = S.units[label]
                    local was = u.OnStopReclaim
                    u.OnStopReclaim = function(self, t)
                        K.note(S, name .. ' stop ' .. tostring(t ~= nil) .. ',')
                        return was(self, t)
                    end
                end
                S.w.OnReclaimed = function(self, by)
                    K.note(S, 'by ' .. (by == S.units.h and 'guard' or 'eng') .. ',')
                end
            end},
            reclaim('e', 'w'),
            guard('h', 'e'),
            {'till', function(S) return told(S) ~= '' end, 50, as = 'reclaimed'},
            {'check', 'gone', function(S) return S.w:BeenDestroyed() end, {eq = true}},
            {'check', 'told', told, {eq = guard_first and 'by guard,eng stop true,' or 'by guard,'}},
            {'run', forget},
            {'wait', 1},
            {'check', 'then', told, {eq = guard_first and 'guard stop false,' or 'eng stop false,guard stop false,'}},
        }})
end

DT.Scene({name = 'brc17-guard-keeps-at-worn-unit', budget = 120, after = sweep,
    case = C .. 'A guard keeps at a unit worn down until its ward finishes it',
    units = {ENGINEER, HELPER},
    steps = {
        target('t', 0, 3),
        {'run', function(S)
            costs('e', PROP, {2, 100, 50})(S)
            costs('h', PROP, {2, 100, 50})(S)
            hear_target('t')(S)
        end},
        reclaim('e', 't'),
        guard('h', 'e'),
        {'till', state('h', 'Reclaiming'), 30, as = 'helps'},
        {'check', 'told', told, {eq = ''}},
        {'clear', 'e'},
        {'wait', 40},
        {'check', 'told', told, {eq = ''}},
        {'check', 'health', health('t'), {eq = 5}},
        {'check', 'helper.on', state('h', 'Reclaiming'), {eq = true}},
        reclaim('e', 't'),
        {'till', function(S) return told(S) ~= '' end, 20, as = 'finished'},
        {'check', 'told', told, {eq = 'reclaimed,wreck 0,'}},
    }})

DT.Scene({name = 'brc18-guard-not-reclaiming-itself', budget = 30, after = sweep,
    case = C .. 'A guard its ward reclaims reclaims itself no more than an ordered one could',
    units = {ENGINEER, HELPER},
    steps = {
        {'run', function(S)
            local h = S.units.h
            h:SetMaxHealth(100)
            h:SetHealth(h, 100)
            costs('e', PROP, {1, 100, 50})(S)
            costs('h', PROP, {1, 100, 50})(S)
        end},
        reclaim('e', 'h'),
        guard('h', 'e'),
        {'till', function(S) return S.units.h:GetHealth() < 100 end, 20, as = 'wears'},
        {'watch', 'self.reclaim', state('h', 'Reclaiming'), 4, 'count', {eq = 0}},
        {'check', 'health', health('h'), {eq = 50}},
    }})

for _, each in {false, true} do
    local of_a_point = each
    DT.Scene({name = 'brc19-guard-ends-reclaim' .. (of_a_point and '-point' or '-unit'), budget = 40, after = sweep,
        case = C .. 'A guard ordered in place of a reclaim ends the reclaim, as any other order',
        units = {ENGINEER, HELPER},
        steps = {
            prop('w', 0, 3),
            {'run', function(S)
                costs('e', PROP, UNIT)(S)
                local u = S.units.e
                local was = u.OnStopReclaim
                u.OnStopReclaim = function(self, t)
                    K.note(S, 'stop')
                    return was(self, t)
                end
            end},
            reclaim('e', 'w'),
            {'till', state('e', 'Reclaiming'), 20, as = 'reclaims'},
            {'run', function(S)
                IssueClearCommands({S.units.e})
                IssueGuard({S.units.e}, of_a_point and S:at(3, 0) or S.units.h)
            end},
            {'wait', 1},
            {'check', 'reclaiming', state('e', 'Reclaiming'), {eq = false}},
            {'check', 'told', told, {eq = 'stop'}},
        }})
end

for _, each in {'unit-then-wreck', 'prop', 'prop-focus', 'unit-let-go'} do
    local how = each
    local steps = {
        target('t', 0, 3),
        prop('w', 3, 3),
        {'run', function(S)
            costs('e', PROP, UNIT)(S)
            hear_target('t')(S)
            if how == 'prop-focus' then
                faf_focus('e')(S)
            end
        end},
    }
    if how == 'unit-then-wreck' or how == 'unit-let-go' then
        table.insert(steps, reclaim('e', 't'))
        table.insert(steps, {'till', function(S) return S.units.t:GetHealth() < 100 end, 20, as = 'wears'})
        table.insert(steps, {'check', 'focus', function(S) return K.focus(S, 'e') end, {eq = 't'}})
        if how == 'unit-then-wreck' then
            table.insert(steps, {'till', function(S) return S.units.t:BeenDestroyed() end, 10, as = 'wreck'})
            table.insert(steps, {'check', 'focus.wreck', function(S) return K.focus(S, 'e') end, {eq = 'none'}})
        else
            table.insert(steps, {'clear', 'e'})
            table.insert(steps, {'wait', 1})
            table.insert(steps, {'check', 'reclaiming', state('e', 'Reclaiming'), {eq = false}})
            table.insert(steps, {'check', 'focus', function(S) return K.focus(S, 'e') end, {eq = 'none'}})
        end
    else
        table.insert(steps, reclaim('e', 'w'))
        table.insert(steps, {'till', state('e', 'Reclaiming'), 20, as = 'reclaims'})
        table.insert(steps, {'check', 'focus', function(S) return K.focus(S, 'e') end, {eq = 'none'}})
    end
    DT.Scene({name = 'brc20-focus-' .. how, budget = 60, after = sweep,
        case = C .. 'GetFocusUnit gives the unit a reclaimer wears down, not its wreck or a prop, and nothing once the reclaim ends',
        units = {ENGINEER},
        steps = steps})
end

for _, each in {0.5, 0.33} do
    local seconds = each
    DT.Scene({name = 'brc21-worn-by-max-health-' .. seconds, budget = 30, after = sweep,
        case = C .. 'A reclaimed unit wears down by its max health over the reclaim time in ticks',
        units = {ENGINEER},
        steps = {
            target('t', 0, 3),
            {'run', costs('e', PROP, {seconds, 100, 50})},
            reclaim('e', 't'),
            {'till', function(S) return S.units.t:GetHealth() < 100 end, 20, as = 'wears'},
            {'check', 'health', health('t'), {near = 100 - 100 / (seconds * 10), tol = 1e-4}},
        }})
end

DT.Scene({name = 'brc23-paused-reclaims-prop', budget = 60, after = sweep,
    case = C .. 'A paused engineer reclaims a prop as an unpaused one',
    units = {ENGINEER},
    steps = {
        prop('w', 0, 3),
        {'run', function(S)
            costs('e', PROP, UNIT)(S)
            S.units.e:SetPaused(true)
        end},
        reclaim('e', 'w'),
        {'till', state('e', 'Reclaiming'), 30, as = 'on.target'},
        record(4, function(S) return {frac = fraction('w')(S), mass = reclaimed(S, 'Mass')} end),
        {'check', 'down', function(S) return first(S, function(r) return r.frac < 1 end) end, {eq = 1}},
        {'check', 'bank', function(S) return S.rows[first(S, function(r) return r.mass > 0 end)].mass end,
            {near = 3, tol = 1e-4}},
    }})

DT.Scene({name = 'brc25-focus-each-tick', budget = 60, after = sweep,
    case = C .. 'A reclaimer hears OnAssignedFocusEntity each tick it wears a unit down, and once more for the unit\'s wreck',
    units = {ENGINEER},
    steps = {
        target('t', 0, 3),
        {'run', function(S)
            costs('e', PROP, UNIT)(S)
            hear_target('t')(S)
            local u = S.units.e
            local start, focus = u.OnStartReclaim, u.OnAssignedFocusEntity
            u.OnStartReclaim = function(self, t)
                K.note(S, 'start,')
                return start(self, t)
            end
            u.OnAssignedFocusEntity = function(self, ...)
                local t = S.units.t
                local ok, hp = pcall(t.GetHealth, t)
                K.note(S, 'focus ' .. arg.n .. ' ' .. (ok and tostring(hp) or 'nil') .. ',')
                if focus then
                    return focus(self, unpack(arg))
                end
            end
        end},
        reclaim('e', 't'),
        {'till', function(S) return string.find(told(S), 'start') ~= nil end, 30, as = 'starts'},
        {'check', 'start', told, {eq = 'start,'}},
        {'run', forget},
        {'till', function(S) return told(S) ~= '' end, 30, as = 'wears'},
        {'check', 'first', told, {eq = 'focus 0 100,'}},
        {'run', forget},
        record(6, function(S)
            local t = told(S)
            S.told = ''
            return t
        end),
        {'check', 'ticks', function(S)
            return table.concat(S.rows, '|')
        end, {eq = 'focus 0 80,|focus 0 60,|focus 0 40,|focus 0 20,reclaimed,wreck 0,focus 0 20,||'}},
    }})

local FRAME = {15, 750, 75}

local function frame_of(fraction_at, hp)
    return {
        {'spawn', {'b', 'uel0105', 1, 0, 6}},
        {'run', function(S)
            K.fill(S)
            S.units.b:SetBuildRate(20)
            IssueBuildMobile({S.units.b}, S:at(0, 3), 'ueb1101', {})
        end},
        {'till', function(S)
            return K.frame_of(S, 'b', 'f') and S.units.f:GetFractionComplete() >= fraction_at
        end, 120, as = 'built.to'},
        {'run', function(S)
            IssueClearCommands({S.units.b})
            Warp(S.units.b, S:at(0, 30))
            if hp then
                S.units.f:SetHealth(S.units.f, hp)
            end
        end},
    }
end

local function with(first, rest)
    local steps = {}
    for _, st in first do
        table.insert(steps, st)
    end
    for _, st in rest do
        table.insert(steps, st)
    end
    return steps
end

local function gap(S)
    local f = S.units.f
    return f:GetHealth() - f:GetMaxHealth() * f:GetFractionComplete()
end

local function apart(S)
    if not S:state('e', 'Reclaiming') then
        return 0
    end
    S.worn = (S.worn or 0) + 1
    if S.worn < 3 then
        return 0
    end
    local g = gap(S)
    S.gmin = math.min(S.gmin or g, g)
    S.gmax = math.max(S.gmax or g, g)
    return S.gmax - S.gmin
end

DT.Scene({name = 'brc26-frame-reclaimed-then-built-on', budget = 300, after = sweep,
    case = C .. 'A unit under construction loses health with its fraction as it is reclaimed, and is built on from where the reclaim left it',
    units = {ENGINEER},
    steps = with(frame_of(0.6), {
        {'run', function(S)
            costs('e', PROP, UNIT, FRAME)(S)
            S.drift = 0
        end},
        reclaim('e', 'f'),
        {'till', function(S)
            S.drift = math.max(S.drift, apart(S))
            return S.units.f:GetFractionComplete() <= 0.2
        end, 200, as = 'to.20'},
        {'check', 'apart', function(S) return S.drift end, {lt = 0.01}},
        {'run', function(S)
            S.left = S.units.f:GetFractionComplete()
            IssueClearCommands({S.units.e})
            IssueRepair({S.units.e}, S.units.f)
        end},
        {'till', function(S) return S.units.f:GetFractionComplete() > S.left end, 30, as = 'builds.on'},
        {'check', 'from.left', function(S) return S.units.f:GetFractionComplete() - S.left end, {lt = 0.01}},
        {'check', 'level', function(S) return math.abs(gap(S)) end, {lt = 0.01}},
    })})

DT.Scene({name = 'brc28-reclaimed-total-each-tick', budget = 60, after = sweep,
    case = C .. 'The army\'s reclaimed total has each step of a reclaim in that step\'s own tick',
    units = {ENGINEER},
    steps = {
        prop('w', 0, 3),
        {'run', costs('e', PROP, UNIT)},
        reclaim('e', 'w'),
        {'till', function(S) return reclaimed(S, 'Mass') > 0 end, 30, as = 'first.step'},
        record(2, function(S) return reclaimed(S, 'Mass') end),
        {'check', 'totals', function(S)
            return string.format('%g %g', S.rows[1], S.rows[2])
        end, {eq = '6 9'}},
    }})

for _, each in {0, 5.9} do
    local produces = each
    DT.Scene({name = 'brc29-step-before-production-' .. produces, budget = 60, after = sweep,
        case = C .. 'A reclaim step banks its own tick\'s float, before the reclaimer\'s production',
        units = {ENGINEER},
        steps = {
            prop('w', 0, 3),
            {'run', function(S)
                costs('e', PROP, UNIT)(S)
                local e = S.units.e
                e:SetProductionPerSecondMass(produces)
                e:SetProductionActive(true)
            end},
            {'wait', 2},
            {'run', function(S) S.income = S.brain:GetEconomyIncome('MASS') end},
            reclaim('e', 'w'),
            {'till', function(S) return reclaimed(S, 'Mass') > 0 end, 30, as = 'first.step'},
            {'wait', 1},
            {'check', 'income', function(S) return S.brain:GetEconomyIncome('MASS') - S.income end,
                {near = 3, tol = 1e-3}},
        }})
end

DT.Scene({name = 'brc30-frame-reclaimed-to-nothing-decays', budget = 300, after = sweep,
    case = C .. 'A unit under construction reclaimed to nothing ends by its own decay, not as reclaimed',
    units = {ENGINEER},
    steps = with(frame_of(0.1), {
        {'run', function(S)
            costs('e', PROP, UNIT, FRAME)(S)
            K.hear(S, 'f', {'OnDecayed', 'OnReclaimed'})
        end},
        reclaim('e', 'f'),
        {'till', function(S) return string.find(told(S), 'OnDecayed') ~= nil end, 250, as = 'decays'},
        {'check', 'told', told, {eq = 'f OnDecayed; '}},
        {'till', function(S) return S:qlen('e') == 0 end, 2, as = 'ends'},
        {'check', 'told', told, {eq = 'f OnDecayed; '}},
    })})

DT.Scene({name = 'brc31-guard-helps-reclaim-frame', budget = 300, after = sweep,
    case = C .. 'A guard helping reclaim a unit under construction takes its health down with it',
    units = {ENGINEER, {'h', 'uel0105', 1, -3, 0}},
    steps = with(frame_of(0.6), {
        {'run', function(S)
            costs('e', PROP, UNIT, FRAME)(S)
            costs('h', PROP, UNIT, FRAME)(S)
            faf_focus('e')(S)
            S.drift = 0
        end},
        reclaim('e', 'f'),
        guard('h', 'e'),
        {'till', function(S)
            S.drift = math.max(S.drift, apart(S))
            return S.units.f:GetFractionComplete() <= 0.2
        end, 200, as = 'to.20', expect = {lt = 55}},
        {'check', 'apart', function(S) return S.drift end, {lt = 0.01}},
    })})

local function walk_to_tree(S)
    local p = CreateProp(S:at(-9.7465, 7.3718), TREE)
    p:SetMaxReclaimValues(1, 1, 30, 0)
    p:SetReclaimValues(1, 1, 30, 0)
    S.tree = p
    costs('e', PROP, UNIT)(S)
    IssueReclaim({S.units.e}, p)
end

local function goal(S)
    return S:goal('e')
end

for _, each in {false, true} do
    local stands = each
    local units = {ENGINEER}
    if stands then
        table.insert(units, {'o', 'dtbrc_target', 1, -8, 5})
    end
    DT.Scene({name = 'brc32-walks-to-place' .. (stands and '-taken' or ''), budget = 200, after = sweep,
        case = stands and C .. 'A reclaimer\'s place is no place another unit stands on'
            or C .. 'A reclaimer out of reach walks to the cell nearest it a cell clear of the prop\'s, and reclaims from there',
        units = units,
        steps = {
            {'run', walk_to_tree},
            {'till', function(S) return goal(S) ~= '0.00,0.00' end, 3, as = 'sets.out'},
            {'check', 'goal', function(S)
                local g = S.units.e:GetNavigator():GetGoalPos()
                local p = S.tree:GetPosition()
                local ring = math.max(math.abs(math.floor(g[1]) - math.floor(p[1])),
                    math.abs(math.floor(g[3]) - math.floor(p[3])))
                return ring .. ' ' .. goal(S)
            end, stands and {match = '^2 ', ne = '2 -8.00,5.00'} or {eq = '2 -8.00,5.00'}},
            {'till', state('e', 'Reclaiming'), 190, as = 'reclaims'},
            {'check', 'clear', function(S)
                local p = S.tree:GetPosition()
                local x, z = S:xz('e')
                return math.sqrt((x - p[1] + S.ox) * (x - p[1] + S.ox) + (z - p[3] + S.oz) * (z - p[3] + S.oz))
            end, {gt = 2}},
        }})
end

for _, each in {false, true} do
    local gone = each
    DT.Scene({name = 'brc34-walks-on' .. (gone and '-tree-gone' or '-tree-standing'), budget = 200, after = sweep,
        case = C .. 'A reclaimer walks on to its place when its target goes on the way, and the order ends there',
        units = {ENGINEER},
        steps = {
            {'run', walk_to_tree},
            {'till', function(S) return goal(S) ~= '0.00,0.00' end, 3, as = 'sets.out'},
            {'wait', 1},
            {'run', function(S)
                if gone then
                    S.tree:Destroy()
                end
            end},
            {'wait', 1},
            {'check', 'goal', goal, {eq = '-8.00,5.00'}},
            {'check', 'queue', qlen('e'), {eq = 1}},
            {'till', function(S) return S:speed('e') == 0 and S:off('e', -8, 5) < 1 end, 150, as = 'arrives'},
            {'wait', 1},
            {'check', 'queue', qlen('e'), {eq = gone and 0 or 1}},
        }})
end

