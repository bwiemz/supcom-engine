local K = setmetatable({}, {__index = function(_, k) return import('/lua/dualtest/build/kit.lua')[k] end})

local function sweep(S)
    K.sweep(S)
end

DT.Blueprint('dtbw_facing', {base = 'uel0105', set = {Economy = {NeedToFaceTargetToBuild = true}}})

local C = 'test_build_on_wreck.cpp: '
local TREE = '/env/evergreen/props/trees/pine06_prop.bp'
local SITE = {0, 4}

local function costs(time, energy, mass)
    return function(S)
        S.units.e.GetReclaimCosts = function(self, target) return time, energy, mass end
    end
end

local function wreck(bp)
    return {'run', function(S)
        local u = CreateUnitHPR(bp, S.armies[1], S.ox + SITE[1], GetSurfaceHeight(S.ox + SITE[1], S.oz + SITE[2]),
            S.oz + SITE[2], 0, 0, 0)
        S.wreck = u:CreateWreckageProp(0)
        u:Destroy()
    end}
end

local function build(bp, rate)
    return {'run', function(S)
        K.fill(S)
        if rate then
            S.units.e:SetBuildRate(rate)
        end
        IssueBuildMobile({S.units.e}, S:at(SITE[1], SITE[2]), bp, {})
    end}
end

local function framed(S)
    if K.frame_of(S, 'e', 'frame') then
        return true
    end
    for _, u in K.near(S, SITE[1], SITE[2], 0.5) do
        if u ~= S.units.e then
            K.adopt(S, 'frame', u)
            return true
        end
    end
    return false
end

local function gone(key)
    return function(S) return S[key]:BeenDestroyed() end
end

local function fraction(S)
    return S.units.frame:GetFractionComplete()
end

local function state(label, name)
    return function(S) return S:state(label, name) end
end

local function told(S)
    return K.told(S)
end

local function hear_orders(S)
    local u = S.units.e
    for _, name in {'OnStartBuild', 'OnStopBuild'} do
        local method = name
        local word = method == 'OnStartBuild' and 'start ' or 'stop '
        local was = u[method]
        u[method] = function(self, unit, order)
            K.note(S, word .. (unit and '' or 'nil ') .. tostring(order) .. ' ')
            return was(self, unit, order)
        end
    end
    local failed = u.OnFailedToBuild
    u.OnFailedToBuild = function(self)
        K.note(S, 'failed ')
        return failed(self)
    end
end

local ENGINEER = {'e', 'uel0105', 1, 0, 0}

DT.Scene({name = 'bbw1-own-wreck-half-built', budget = 40, after = sweep,
    case = C .. 'A structure built on its own wreck starts half built, and the wreck goes',
    units = {ENGINEER},
    steps = {
        wreck('ueb1101'),
        {'run', costs(1, 0, 30)},
        build('ueb1101'),
        {'till', framed, 20, as = 'frame'},
        {'check', 'fraction', fraction, {ge = 0.5, lt = 0.52}},
        {'check', 'wreck.gone', gone('wreck'), {eq = true}},
    }})

DT.Scene({name = 'bbw2-other-wreck-reclaimed-first', budget = 60, after = sweep,
    case = C .. 'A wreck of another structure is reclaimed before the build starts',
    units = {ENGINEER},
    steps = {
        wreck('ueb1101'),
        {'run', costs(1, 0, 30)},
        build('ueb1105'),
        {'wait', 2},
        {'check', 'frame', framed, {eq = false}},
        {'check', 'queue', function(S) return S:qlen('e') end, {eq = 1}},
        {'till', state('e', 'Reclaiming'), 10, as = 'reclaims'},
        {'check', 'frame', framed, {eq = false}},
        {'till', framed, 20, as = 'frame'},
        {'check', 'wreck.gone', gone('wreck'), {eq = true}},
        {'check', 'fraction', fraction, {lt = 0.05}},
    }})

local function first(S, pick)
    for i, t in S.ticks do
        if pick(t) then
            return i
        end
    end
    return 0
end

DT.Scene({name = 'bbw3-site-reclaim-ticks', budget = 60, after = sweep,
    case = C .. 'A build\'s site is reclaimed from the tick after the order first runs, and the build goes on in the tick the reclaim ends',
    units = {ENGINEER},
    steps = {
        wreck('ueb1101'),
        {'run', function(S)
            costs(0.8, 0, 8)(S)
            K.hear(S, 'e', {'OnStartReclaim', 'OnStopReclaim'})
            S.ticks = {}
        end},
        build('ueb1105'),
        {'watch', 'ticks', function(S)
            local t = S.ticks
            local n = table.getn(t) + 1
            t[n] = {told = told(S), gone = S.wreck:BeenDestroyed(), built = S.units.e:GetFocusUnit() ~= nil}
            S.told = ''
            return 0
        end, 40, 'count'},
        {'check', 'first', function(S) return S.ticks[1].told end, {eq = ''}},
        {'check', 'start', function(S) return S.ticks[2].told end, {eq = 'e OnStartReclaim; '}},
        {'check', 'stop.after.gone', function(S)
            return first(S, function(t) return t.told == 'e OnStopReclaim; ' end) - first(S, function(t) return t.gone end)
        end, {eq = 1}},
        {'check', 'built.after.gone', function(S)
            return first(S, function(t) return t.built end) - first(S, function(t) return t.gone end)
        end, {ge = 2, le = 3}},
    }})

DT.Scene({name = 'bbw5-stopped-clearing-stops-reclaim', budget = 30, after = sweep,
    case = C .. 'A build stopped while it clears its site stops reclaiming',
    units = {ENGINEER},
    steps = {
        wreck('ueb1101'),
        {'run', costs(1, 0, 30)},
        build('ueb1105'),
        {'till', state('e', 'Reclaiming'), 10, as = 'reclaims'},
        {'clear', 'e'},
        {'wait', 1},
        {'check', 'stopped', state('e', 'Reclaiming'), {eq = false}},
    }})

DT.Scene({name = 'bbw7-worthless-wreck-cleared', budget = 40, after = sweep,
    case = C .. 'A wreck worth nothing is reclaimed off the site all the same',
    units = {ENGINEER},
    steps = {
        wreck('ueb1101'),
        {'run', costs(1, 0, 0)},
        build('ueb1105'),
        {'till', framed, 20, as = 'frame'},
        {'check', 'wreck.gone', gone('wreck'), {eq = true}},
    }})

DT.Scene({name = 'bbw8-paused-clears-then-retries', budget = 100, after = sweep,
    case = C .. 'A paused engineer clears its site, then makes its frame only on a retry after unpause',
    units = {ENGINEER},
    steps = {
        wreck('ueb1101'),
        {'run', function(S)
            costs(1, 0, 30)(S)
            S.units.e:SetPaused(true)
        end},
        build('ueb1105'),
        {'till', gone('wreck'), 40, as = 'cleared'},
        {'wait', 15},
        {'check', 'frame', framed, {eq = false}},
        {'check', 'queue', function(S) return S:qlen('e') end, {eq = 1}},
        {'run', function(S) S.units.e:SetPaused(false) end},
        {'till', framed, 20, as = 'frame', expect = {le = 10}},
    }})

DT.Scene({name = 'bbw9-paused-frame-decays', budget = 80, after = sweep,
    case = C .. 'A paused engineer\'s frame decays while it holds it, and builds on after a retry',
    units = {ENGINEER},
    steps = {
        build('ueb1101'),
        {'till', framed, 10, as = 'frame'},
        {'wait', 2},
        {'run', function(S)
            S.frac = fraction(S)
            S.work = K.progress(S, 'e')
            S.units.e:SetPaused(true)
        end},
        {'wait', 15},
        {'check', 'building', state('e', 'Building'), {eq = true}},
        {'check', 'queue', function(S) return S:qlen('e') end, {eq = 1}},
        {'check', 'work', function(S) return K.progress(S, 'e') - S.work end, {eq = 0}},
        {'check', 'decayed', function(S) return fraction(S) - S.frac end, {lt = 0}},
        {'run', function(S)
            S.units.e:SetPaused(false)
            S.last = fraction(S)
        end},
        {'wait', 1},
        {'check', 'still.decays', function(S) return fraction(S) - S.last end, {lt = 0}},
        {'run', function(S) S.last = fraction(S) end},
        {'till', function(S) return fraction(S) > S.last end, 20, as = 'builds.on'},
    }})

DT.Scene({name = 'bbw10-faces-site-first', budget = 60, after = sweep,
    case = C .. 'A builder that must face its site turns to it before it builds',
    units = {{'e', 'dtbw_facing', 1, 0, 0, heading = 180}},
    steps = {
        build('ueb1101'),
        {'wait', 1},
        {'check', 'frame', framed, {eq = false}},
        {'till', framed, 30, as = 'frame'},
        {'check', 'off.site', function(S)
            local x, z = S:xz('e')
            local d = math.atan2(SITE[1] - x, SITE[2] - z) - S.units.e:GetHeading()
            while d > math.pi do
                d = d - 2 * math.pi
            end
            while d < -math.pi do
                d = d + 2 * math.pi
            end
            return math.abs(d)
        end, {lt = 0.32}},
    }})

DT.Scene({name = 'bbw12-start-stop-order', budget = 60, after = sweep,
    case = C .. 'A mobile build tells OnStartBuild and OnStopBuild its order',
    units = {ENGINEER},
    steps = {
        {'run', hear_orders},
        build('ueb1101', 50),
        {'till', framed, 20, as = 'frame'},
        {'till', function(S) return S:qlen('e') == 0 end, 50, as = 'done'},
        {'check', 'built', function(S) return K.built(S, 'frame') end, {eq = 'done'}},
        {'check', 'told', told, {eq = 'start MobileBuild stop MobileBuild '}},
    }})

DT.Scene({name = 'bbw13-cleared-lets-go', budget = 40, after = sweep,
    case = C .. 'A mobile build whose orders are cleared is let go at once, its frame left',
    units = {ENGINEER},
    steps = {
        {'run', hear_orders},
        build('ueb1101'),
        {'till', framed, 10, as = 'frame'},
        {'clear', 'e'},
        {'check', 'focus', function(S) return K.focus(S, 'e') end, {eq = 'none'}},
        {'check', 'told', told, {eq = 'start MobileBuild stop MobileBuild failed '}},
        {'check', 'frame', function(S) return K.built(S, 'frame') end, {eq = 'unfinished'}},
    }})

DT.Scene({name = 'bbw14-unit-gone-mobile', budget = 40, after = sweep,
    case = C .. 'A build whose unit is gone stops with nil for it, and fails as its task does',
    units = {ENGINEER},
    steps = {
        build('ueb1101'),
        {'till', framed, 10, as = 'frame'},
        {'run', function(S)
            hear_orders(S)
            S.units.frame:Destroy()
        end},
        {'wait', 1},
        {'check', 'focus', function(S) return K.focus(S, 'e') end, {eq = 'none'}},
        {'check', 'told', told, {eq = 'stop nil MobileBuild failed '}},
    }})

DT.Scene({name = 'bbw14-unit-gone-factory', budget = 40, after = sweep,
    case = C .. 'A build whose unit is gone stops with nil for it, and fails as its task does',
    units = {{'e', 'ueb0101', 1, 0, 0}},
    steps = {
        {'run', function(S)
            K.fill(S)
            IssueBuildFactory({S.units.e}, 'uel0201', 1)
        end},
        {'till', framed, 10, as = 'frame'},
        {'wait', 3},
        {'run', function(S)
            hear_orders(S)
            S.units.frame:Destroy()
        end},
        {'wait', 1},
        {'check', 'focus', function(S) return K.focus(S, 'e') end, {eq = 'none'}},
        {'check', 'told', told, {eq = 'failed stop nil FactoryBuild '}},
    }})

local function once(S, replace)
    S.stops, S.failed = 0, 0
    local u = S.units.e
    local stop, fail = u.OnStopBuild, u.OnFailedToBuild
    u.OnStopBuild = function(self, unit, order)
        S.stops = S.stops + 1
        stop(self, unit, order)
        if S.stops == 1 and not S.starting then
            IssueClearCommands({self})
            if replace then
                IssueMove({self}, S:at(30, 30))
            end
        end
    end
    u.OnFailedToBuild = function(self)
        S.failed = S.failed + 1
        fail(self)
    end
end

local function ends(failures, queue)
    return {
        {'check', 'stops', function(S) return S.stops end, {eq = 1}},
        {'check', 'failed', function(S) return S.failed end, {eq = failures}},
        {'check', 'focus', function(S) return K.focus(S, 'e') end, {eq = 'none'}},
        {'check', 'queue', function(S) return S:qlen('e') end, {eq = queue}},
    }
end

local function scene(name, steps, tail)
    for _, st in tail do
        table.insert(steps, st)
    end
    DT.Scene({name = 'bbw15-' .. name, budget = 80, after = sweep,
        case = C .. 'A build callback can clear its orders without stopping the build twice',
        units = {ENGINEER},
        steps = steps})
end

scene('cancelled', {
    {'run', function(S) once(S, false) end},
    build('ueb1101'),
    {'till', framed, 10, as = 'frame'},
    {'clear', 'e'},
    {'wait', 1},
    {'check', 'frame', function(S) return K.built(S, 'frame') end, {eq = 'unfinished'}},
}, ends(1, 0))

scene('onstartbuild-replaces', {
    {'run', function(S)
        once(S, false)
        local u = S.units.e
        local start = u.OnStartBuild
        u.OnStartBuild = function(self, unit, order)
            start(self, unit, order)
            S.starting = true
            IssueClearCommands({self})
            IssueMove({self}, S:at(30, 30))
            S.starting = false
        end
    end},
    build('ueb1101'),
    {'till', framed, 10, as = 'frame'},
    {'wait', 1},
    {'check', 'frame', function(S) return K.built(S, 'frame') end, {eq = 'unfinished'}},
}, ends(1, 1))

for _, each in {'clears', 'replaces'} do
    local how = each
    scene('onstopbuild-' .. how, {
        {'run', function(S) once(S, how == 'replaces') end},
        build('ueb1101', 50),
        {'till', framed, 20, as = 'frame'},
        {'till', function(S) return K.built(S, 'frame') == 'done' end, 60, as = 'done'},
        {'wait', 1},
    }, ends(0, how == 'replaces' and 1 or 0))
end

scene('onstopbeingbuilt-clears', {
    {'run', function(S) once(S, false) end},
    build('ueb1101', 50),
    {'till', framed, 10, as = 'frame'},
    {'run', function(S)
        local f = S.units.frame
        local was = f.OnStopBeingBuilt
        f.OnStopBeingBuilt = function(self, builder, layer)
            IssueClearCommands({S.units.e})
            return was(self, builder, layer)
        end
    end},
    {'till', function(S) return K.built(S, 'frame') == 'done' end, 60, as = 'done'},
    {'wait', 1},
}, ends(0, 0))

local function shaped(shape, dx, dz, yaw)
    return function(S)
        local p = CreateProp(S:at(SITE[1] + dx, SITE[2] + dz), TREE)
        if shape[1] == 'Box' then
            p:SetPropCollision('Box', 0, 0.5, 0, shape[2], 0.5, shape[3])
        else
            p:SetPropCollision('Sphere', 0, 0, 0, shape[2])
        end
        if yaw ~= 0 then
            p:SetOrientation({0, math.sin(yaw / 2), 0, math.cos(yaw / 2)}, true)
        end
        S.prop = p
    end
end

for _, each in {{'box-reaching-in', {'Box', 1.7, 0.5}, 2, 0, 0, true},
                {'box-short', {'Box', 0.7, 0.5}, 2, 0, 0, false},
                {'box-turned-in', {'Box', 2.2, 0.5}, 0, 2.5, 1.5707964, true},
                {'box-not-turned', {'Box', 2.2, 0.5}, 0, 2.5, 0, false},
                {'sphere-reaching-in', {'Sphere', 1.7}, 2, 0, 0, true},
                {'sphere-short', {'Sphere', 0.7}, 2, 0, 0, false}} do
    local row = each
    local cleared = row[6]
    DT.Scene({name = 'bbw16-prop-' .. row[1], budget = 80, after = sweep,
        case = C .. 'A prop is cleared off the site if its shape meets the footprint, wherever its centre',
        units = {ENGINEER},
        steps = {
            {'run', function(S)
                shaped(row[2], row[3], row[4], row[5])(S)
                costs(1, 0, 30)(S)
            end},
            build('ueb1101'),
            {'till', framed, 40, as = 'frame'},
            {'check', 'cleared', gone('prop'), {eq = cleared}},
        }})
end

DT.Scene({name = 'bbw17-nearest-prop-first', budget = 80, after = sweep,
    case = C .. 'The site\'s props are cleared nearest the builder first',
    units = {ENGINEER},
    steps = {
        {'run', function(S)
            shaped({'Box', 0.5, 0.5}, 0, 0.7, 0)(S)
            S.far = S.prop
            shaped({'Box', 0.5, 0.5}, 0, -0.7, 0)(S)
            S.near = S.prop
            costs(1, 0, 30)(S)
        end},
        build('ueb1101'),
        {'till', function(S) return S.near:BeenDestroyed() or S.far:BeenDestroyed() end, 40, as = 'first'},
        {'check', 'near.first', function(S)
            return tostring(S.near:BeenDestroyed()) .. ' ' .. tostring(S.far:BeenDestroyed())
        end, {eq = 'true false'}},
        {'till', gone('far'), 30, as = 'then.far'},
    }})

