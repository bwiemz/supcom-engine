local K = setmetatable({}, {__index = function(_, k) return import('/lua/dualtest/build/kit.lua')[k] end})

local function sweep(S)
    K.sweep(S)
end

DT.Blueprint('dtbs_tank', {chassis = 'land', weapons = {}})
DT.Blueprint('dtbs_facing', {base = 'uel0105', set = {Economy = {NeedToFaceTargetToBuild = true}}})
DT.Blueprint('dtbs_nobuild', {base = 'uel0105', set = {Economy = {BuildableCategory = {'ueb0101'}}}})
DT.Blueprint('dtbs_rebuilder', {base = 'uel0105', add = {'REBUILDER'}})
DT.Blueprint('dtbs_rooted', {base = 'uel0105', set = {Physics = {MaxSpeed = 0}}})

local C = 'test_build_site_units.cpp: '

local function told(S)
    return K.told(S)
end

local function failed(label)
    return {'run', function(S) K.hear(S, label, {'OnFailedToBuild'}) end}
end

local function build(label, bp, x, z, rate)
    return {'run', function(S)
        K.fill(S)
        if rate then
            S.units[label]:SetBuildRate(rate)
        end
        IssueBuildMobile({S.units[label]}, S:at(x, z), bp, {})
    end}
end

local function framed(builder, label)
    return function(S) return K.frame_of(S, builder, label or 'frame') end
end

local function qlen(label)
    return function(S) return S:qlen(label) end
end

local function state(label, name)
    return function(S) return S:state(label, name) end
end

local function off_site(label, half)
    return function(S)
        local x, z = S:xz(label)
        return math.abs(x) > half + 0.58 or math.abs(z) > half + 0.58
    end
end

local function at(label)
    return function(S) return S:pos(label) end
end

local function warp(label, x, z)
    return {'warp', label, x, z}
end

local ENGINEER = {'e', 'uel0105', 1, 0, 12}

DT.Scene({name = 'bbs1-idle-tanks-sent-off', budget = 260, after = sweep,
    case = C .. 'Its army\'s idle tanks on a build site are sent off it, with no order, and then it is built',
    units = {ENGINEER, {'t1', 'dtbs_tank', 1, -1, -1}, {'t2', 'dtbs_tank', 1, 1, 1}, {'t3', 'dtbs_tank', 1, 1.7, -1.5}},
    steps = {
        failed('e'),
        {'wait', 1},
        build('e', 'ueb0101', 0, 0),
        {'till', framed('e'), 200, as = 'frame', expect = {gt = 49}},
        {'check', 't1.off', off_site('t1', 2.5), {eq = true}},
        {'check', 't2.off', off_site('t2', 2.5), {eq = true}},
        {'check', 't3.off', off_site('t3', 2.5), {eq = true}},
        {'check', 'orders', function(S) return S:qlen('t1') + S:qlen('t2') + S:qlen('t3') end, {eq = 0}},
        {'check', 'failed', told, {eq = ''}},
    }})

DT.Scene({name = 'bbs2-foe-stays-build-waits', budget = 260, after = sweep,
    case = C .. 'Another army\'s tank on a build site stays, and the build waits until it is gone',
    units = {ENGINEER, {'foe', 'dtbs_tank', 2, 0, 0}},
    steps = {
        failed('e'),
        {'wait', 1},
        build('e', 'ueb0101', 0, 0),
        {'wait', 150},
        {'check', 'frame', framed('e'), {eq = false}},
        {'check', 'ordered', qlen('e'), {eq = 1}},
        {'check', 'foe.stays', at('foe'), {eq = '0.00,0.00'}},
        {'check', 'foe.still', function(S) return S:speed('foe') end, {eq = 0}},
        warp('foe', 0, -20),
        {'till', framed('e'), 49, as = 'frame'},
        {'check', 'failed', told, {eq = ''}},
    }})

DT.Scene({name = 'bbs3-never-clears-fails', budget = 640, after = sweep,
    case = C .. 'A build whose site never clears fails at its 12th look, 11 waits of 49 ticks after the first',
    units = {ENGINEER, {'foe', 'dtbs_tank', 2, 0, 0}},
    steps = {
        failed('e'),
        {'wait', 1},
        build('e', 'ueb0101', 0, 0),
        {'till', function(S) return S:qlen('e') == 0 end, 620, as = 'fails', expect = {ge = 11 * 49, le = 11 * 49 + 40}},
        {'check', 'frame', framed('e'), {eq = false}},
        {'check', 'failed', told, {eq = 'e OnFailedToBuild; '}},
    }})

for _, each in {false, true} do
    local walked = each
    DT.Scene({name = 'bbs4-pushed-out-of-reach' .. (walked and '-after-walk' or ''), budget = 300, after = sweep,
        case = C .. 'A builder pushed out of reach while units hold up its site builds from there once they are gone',
        units = {{'e', 'uel0105', 1, 0, walked and 30 or 12}, {'foe', 'dtbs_tank', 2, 0, 0}},
        steps = {
            failed('e'),
            {'wait', 1},
            build('e', 'ueb0101', 0, 0),
            {'wait', walked and 200 or 60},
            warp('e', 0, 20),
            warp('foe', 0, -20),
            {'till', framed('e'), 49, as = 'frame'},
            {'check', 'ordered', qlen('e'), {eq = 1}},
            {'check', 'failed', told, {eq = ''}},
            {'check', 'stays', at('e'), {eq = '0.00,20.00'}},
        }})
end

DT.Scene({name = 'bbs5-faces-once', budget = 200, after = sweep,
    case = C .. 'A builder that must face its site turns to it once, not again after a wait for units on it',
    units = {{'e', 'dtbs_facing', 1, 0, 12}, {'foe', 'dtbs_tank', 2, 0, 0}},
    steps = {
        {'wait', 1},
        build('e', 'ueb0101', 0, 0),
        {'wait', 60},
        {'run', function(S)
            S.units.e:SetOrientation({0, 0, 0, 1}, true)
            Warp(S.units.foe, S:at(0, -20))
        end},
        {'till', framed('e'), 49, as = 'frame'},
        {'check', 'heading', function(S) return S.units.e:GetHeading() end, {eq = 0}},
    }})

DT.Scene({name = 'bbs6-out-of-reach-immobile-fails', budget = 20, after = sweep,
    case = C .. 'A builder out of reach that cannot move fails its build the tick after it takes it, with OnFailedToBuild',
    units = {{'e', 'dtbs_rooted', 1, 0, 30}},
    steps = {
        failed('e'),
        {'wait', 1},
        build('e', 'ueb0101', 0, 0),
        {'wait', 1},
        {'check', 'ordered', qlen('e'), {eq = 1}},
        {'check', 'failed', told, {eq = ''}},
        {'wait', 1},
        {'check', 'ordered', qlen('e'), {eq = 0}},
        {'check', 'frame', framed('e'), {eq = false}},
        {'check', 'failed', told, {eq = 'e OnFailedToBuild; '}},
    }})

DT.Scene({name = 'bbs12-factory-waits-for-tank', budget = 120, after = sweep,
    case = C .. 'A factory waits for its army\'s idle tank to be sent off its footprint, then builds',
    units = {{'f', 'ueb0101', 1, 20, 0}, {'t', 'dtbs_tank', 1, 20.5, 0}},
    steps = {
        {'wait', 1},
        {'run', function(S)
            K.fill(S)
            IssueBuildFactory({S.units.f}, 'uel0201', 1)
        end},
        {'wait', 1},
        {'check', 'frame', framed('f'), {eq = false}},
        {'till', framed('f'), 100, as = 'frame', expect = {eq = 49}},
        {'check', 'orders', qlen('t'), {eq = 0}},
        {'check', 'off', function(S)
            local x, z = S:xz('t')
            return math.abs(x - 20) > 2.5 or math.abs(z) > 2.5
        end, {eq = true}},
    }})

for _, each in {'own-with-order', 'foe'} do
    local who = each
    DT.Scene({name = 'bbs13-factory-held-' .. who, budget = who == 'foe' and 640 or 40, after = sweep,
        case = C .. 'A factory\'s footprint holds it up only by idle units: one with an order, or another army\'s that never goes',
        units = {{'f', 'ueb0101', 1, 20, 0}, {'t', 'dtbs_tank', who == 'foe' and 2 or 1, 20.5, 0}},
        steps = {
            {'run', function(S)
                K.fill(S)
                if who ~= 'foe' then
                    IssueMove({S.units.t}, S:at(20.5, -30))
                end
            end},
            {'wait', 1},
            {'run', function(S) IssueBuildFactory({S.units.f}, 'uel0201', 1) end},
            {'wait', who == 'foe' and 600 or 2},
            {'check', 'frame', framed('f'), {eq = who ~= 'foe'}},
            {'check', 'queue', qlen('f'), {eq = 1}},
        }})
end

local function frame_gone(label, killed)
    return {'run', function(S)
        S.progress = K.progress(S, label)
        S.first = S.units.frame
        if killed then
            S.units.frame:Kill()
        else
            S.units.frame:Destroy()
        end
    end}
end

for _, b in {'factory', 'upgrade', 'guard'} do
    local builder = b
    for _, k in {true, false} do
        local killed = k
        for _, st in {false, true} do
            local stopped = st
            local units = {{'b', 'ueb0101', 1, 20, 0}}
            if builder == 'guard' then
                table.insert(units, {'ward', 'ueb0101', 1, 40, 0})
            end
            local steps = {
                {'run', function(S)
                    K.fill(S)
                    K.hear(S, 'b', {'OnFailedToBuild'})
                    S.units.b:SetBuildRate(200)
                    if builder == 'upgrade' then
                        IssueUpgrade({S.units.b}, 'ueb0201')
                    elseif builder == 'guard' then
                        IssueBuildFactory({S.units.ward}, 'uel0201', 2)
                        IssueFactoryAssist({S.units.b}, S.units.ward)
                    else
                        IssueBuildFactory({S.units.b}, 'uel0201', 1)
                    end
                end},
                {'till', framed('b'), 20, as = 'builds'},
                {'till', function(S) return K.progress(S, 'b') >= 0.5 end, 60, as = 'half'},
                frame_gone('b', killed),
                {'check', 'failed', told, {eq = ''}},
                {'wait', 1},
                {'check', 'failed', told, {eq = 'b OnFailedToBuild; '}},
                {'check', 'focus', function(S) return K.focus(S, 'b') end, {eq = 'none'}},
                {'check', 'queue', qlen('b'), {eq = 1}},
                {'check', 'progress', function(S) return K.progress(S, 'b') - S.progress end, {eq = 0}},
            }
            if stopped then
                table.insert(steps, {'clear', 'b'})
                table.insert(steps, {'wait', 1})
                table.insert(steps, {'check', 'progress.stopped', function(S) return K.progress(S, 'b') end, {eq = 0}})
            else
                table.insert(steps, {'till', framed('b'), 50, as = 'anew', expect = {eq = 9}})
                table.insert(steps, {'check', 'new.frame', function(S) return S.units.frame ~= S.first end, {eq = true}})
                table.insert(steps, {'check', 'failed', told, {eq = 'b OnFailedToBuild; '}})
            end
            DT.Scene({name = 'bbs14-' .. builder .. (killed and '-killed' or '-destroyed') .. (stopped and '-stopped' or ''),
                budget = 160, after = sweep,
                case = C .. 'A factory, a structure upgrading and a factory building for the one it guards drop a frame killed or destroyed, keep their progress, and begin it anew 9 ticks on unless stopped',
                units = units,
                steps = steps})
        end
    end
end

for _, each in {false, true} do
    local paused = each
    DT.Scene({name = 'bbs15-frame-killed-' .. (paused and 'paused' or 'working'), budget = 80, after = sweep,
        case = C .. 'A mobile builder whose frame is killed fails its order, a paused one at its next look 9 ticks on, and the frame decays',
        units = {{'e', 'uel0105', 1, 0, 4}},
        steps = {
            failed('e'),
            build('e', 'ueb1101', 0, 0, 20),
            {'till', framed('e'), 20, as = 'frame'},
            {'wait', 2},
            {'run', function(S) S.units.e:SetPaused(paused) end},
            {'wait', 1},
            {'check', 'focus', function(S) return K.focus(S, 'e') end, {eq = 'frame'}},
            {'run', function(S)
                S.killed_at = S:t()
                S.fraction = S.units.frame:GetFractionComplete()
                S.units.frame.OnKilled = function(self) end
                S.units.frame:Kill()
            end},
            {'watch', 'after', function(S)
                local t = S:t() - S.killed_at
                if not S.fails_at and S:qlen('e') == 0 then
                    S.fails_at = t
                end
                local f = S.units.frame
                if not S.decays_at and not f:BeenDestroyed() and f:GetFractionComplete() < S.fraction then
                    S.decays_at = t
                end
                return 0
            end, 12, 'count'},
            {'check', 'fails', function(S) return S.fails_at end, {eq = paused and 9 or 1}},
            {'check', 'failed', told, {eq = 'e OnFailedToBuild; '}},
            {'check', 'decays', function(S) return S.decays_at or 'never' end, {le = 3}},
        }})
end

for _, each in {true, false} do
    local touching = each
    local dx = touching and 1.1 or 2.1
    DT.Scene({name = 'bbs17-own-skirt-' .. (touching and 'touching' or 'clear'), budget = 80, after = sweep,
        case = C .. 'A builder in reach whose own skirt touches the site\'s walks off it before it builds; one a cell further builds where it stands',
        units = {{'e', 'uel0105', 1, dx, 0}},
        steps = {
            failed('e'),
            {'wait', 1},
            {'run', function(S) S.at_e = S:pos('e') end},
            build('e', 'ueb1101', 0, 0),
            {'till', framed('e'), 60, as = 'frame'},
            {'check', 'moved', function(S) return S:pos('e') ~= S.at_e end, {eq = touching}},
            {'check', 'failed', told, {eq = ''}},
        }})
end

local function heads_to_site(S)
    local goal = S.units.g:GetNavigator():GetGoalPos()
    if not goal then
        return false
    end
    local dx, dz = goal[1] - S.ox + 20, goal[3] - S.oz + 20
    return math.sqrt(dx * dx + dz * dz) < 6
end

for _, t in {false, true} do
    local through_tank = t
    for _, g in {'builder', 'non-builder', 'rebuilder'} do
        local guard = g
        local takes_up = guard == 'builder'
        local bp = guard == 'builder' and 'uel0105' or guard == 'non-builder' and 'dtbs_nobuild' or 'dtbs_rebuilder'
        local units = {{'e', 'uel0105', 1, 0, 12}, {'g', bp, 1, 6, 12}}
        if through_tank then
            table.insert(units, {'t', 'dtbs_tank', 1, 3, 12})
        end
        local steps = {
            {'run', function(S)
                K.fill(S)
                local ward = S.units.e
                if through_tank then
                    IssueGuard({S.units.t}, S.units.e)
                    ward = S.units.t
                end
                IssueBuildMobile({S.units.e}, S:at(-20, -20), 'ueb1101', {})
                IssueGuard({S.units.g}, ward)
            end},
        }
        local starts = through_tank and 7 or 2
        if takes_up then
            table.insert(steps, {'till', heads_to_site, 20, as = 'sets.out', expect = {eq = starts}})
        else
            table.insert(steps, {'wait', starts + 2})
            table.insert(steps, {'check', 'takes.up', heads_to_site, {eq = false}})
        end
        table.insert(steps, {'check', 'queue', qlen('g'), {eq = 1}})
        DT.Scene({name = 'bbs18-guard-' .. guard .. (through_tank and '-through-tank' or ''), budget = 40, after = sweep,
            case = C .. 'A guard of an engineer with a build at the head of its queue takes the build up itself, starting on the guard task\'s next run: the next tick through an engineer, 6 ticks on through a tank; one that can\'t make it, or a REBUILDER, follows',
            units = units,
            steps = steps})
    end
end

DT.Scene({name = 'bbs19-guard-build-ends-moves-on', budget = 200, after = sweep,
    case = C .. 'A guard\'s own build of its ward\'s building ends with the building, and the guard, looking again at once, moves on with the order queued behind it on the tick the ward\'s build order ends',
    units = {{'e', 'uel0105', 1, 0, 4}, {'g', 'uel0105', 1, 3, 4}},
    steps = {
        failed('e'),
        {'run', function(S)
            K.fill(S)
            IssueBuildMobile({S.units.e}, S:at(0, 0), 'ueb1101', {})
            IssueGuard({S.units.g}, S.units.e)
            IssueMove({S.units.g}, S:at(40, 40))
        end},
        {'till', function(S)
            return K.frame_of(S, 'e', 'frame') and K.focus(S, 'g') == 'frame'
        end, 100, as = 'both.build'},
        {'check', 'queue', qlen('g'), {eq = 2}},
        {'run', function(S) S.units.g:SetBuildRate(500) end},
        {'till', function(S) return S:qlen('e') == 0 end, 60, as = 'ward.done'},
        {'till', function(S) return S:qlen('g') == 1 end, 10, as = 'moves.on', expect = {le = 1}},
        {'check', 'built', function(S) return K.built(S, 'frame') end, {eq = 'done'}},
        {'check', 'failed', told, {eq = ''}},
    }})

for _, b in {true, false} do
    local begun = b
    for _, p in {false, true} do
        local paused = p
        DT.Scene({name = 'bbs21-takes-up-frame' .. (begun and '-begun' or '-none') .. (paused and '-paused' or ''),
            budget = 80, after = sweep,
            case = C .. 'A mobile build takes up a frame begun on its site without waiting for its arm or its pause, and with none there waits for both',
            units = {{'e', 'uel0105', 1, 0, 4}, {'h', 'uel0105', 1, 3, 4}},
            steps = {
                {'run', function(S)
                    K.fill(S)
                    if begun then
                        IssueBuildMobile({S.units.e}, S:at(0, 0), 'ueb1101', {})
                    end
                end},
                {'till', function(S) return not begun or K.frame_of(S, 'e', 'frame') end, 20, as = 'frame'},
                {'run', function(S)
                    S.units.h:SetPaused(paused)
                    S.from = S:t()
                    IssueBuildMobile({S.units.h}, S:at(0, 0), 'ueb1101', {})
                end},
                {'watch', 'took', function(S)
                    if not S.took and S.units.h:GetFocusUnit() then
                        S.took = S:t() - S.from
                    end
                    return 0
                end, 30, 'count'},
                {'check', 'took', function(S) return S.took or 'never' end,
                    begun and {le = 2} or paused and {eq = 'never'} or {gt = 2}},
                {'check', 'same.frame', function(S)
                    return begun and K.focus(S, 'h') or 'none'
                end, begun and {eq = 'frame'} or {eq = 'none'}},
            }})
    end
end
