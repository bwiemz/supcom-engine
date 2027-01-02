DT = {scenes = {}, results = {}, done = false, fails = 0, checks = 0, vision = 100, phase = 10}

function DT.Blueprint()
end

function DT.Projectile()
end

function DT.ProjectileId(id)
    return '/projectiles/' .. id .. '/' .. id .. '_proj.bp'
end

function DT.Scene(def)
    def.group = DT.group
    table.insert(DT.scenes, def)
end

local function fmt(v)
    if type(v) == 'number' then
        if v == math.floor(v) and math.abs(v) < 1e9 then
            return string.format('%d', v)
        end
        return string.format('%.3f', v)
    end
    local text = string.gsub(string.gsub(tostring(v), '\r', '\\r'), '\n', '\\n')
    return text
end

local function xz(x, z)
    return string.format('%.2f,%.2f', x, z)
end

local function met(v, e)
    if not e then
        return true
    end
    if e.eq ~= nil and v ~= e.eq then
        return false
    end
    if e.ne ~= nil and v == e.ne then
        return false
    end
    if e.match and not (type(v) == 'string' and string.find(v, e.match)) then
        return false
    end
    if type(v) == 'number' then
        if e.le and not (v <= e.le) then
            return false
        end
        if e.lt and not (v < e.lt) then
            return false
        end
        if e.ge and not (v >= e.ge) then
            return false
        end
        if e.gt and not (v > e.gt) then
            return false
        end
        if e.near and math.abs(v - e.near) > (e.tol or 0) then
            return false
        end
    elseif e.le or e.lt or e.ge or e.gt or e.near ~= nil then
        return false
    end
    return true
end

local function expect_text(e)
    if not e then
        return '-'
    end
    local parts = {}
    for _, k in {'eq', 'ne', 'le', 'lt', 'ge', 'gt', 'near', 'tol', 'match'} do
        if e[k] ~= nil then
            table.insert(parts, k .. ':' .. fmt(e[k]))
        end
    end
    return table.concat(parts, ';')
end

local S = {}
local state = {}

local Scene = {}
function Scene.__index(s, k)
    local v = state[s].pub[k]
    if v ~= nil then
        return v
    end
    return S[k]
end
function Scene.__newindex(s, k, v)
    if state[s].pub[k] ~= nil or S[k] ~= nil then
        error('S.' .. tostring(k) .. ' is the harness\'s: a scene keeps its own values under other names', 2)
    end
    rawset(s, k, v)
end

function S:t()
    return GetGameTick() - self.start
end

function S:army(k)
    return self.armies[k]
end

function S:u(label)
    return self.units[label]
end

function S:gone(label)
    local u = self.units[label]
    return not u or u:BeenDestroyed()
end

function S:at(x, z)
    local ax, az = self.ox + x, self.oz + z
    return {ax, GetSurfaceHeight(ax, az), az}
end

function S:depth(x, z)
    local ax, az = self.ox + x, self.oz + z
    return GetSurfaceHeight(ax, az) - GetTerrainHeight(ax, az)
end

function S:xz(label)
    local p = self.units[label]:GetPosition()
    return p[1] - self.ox, p[3] - self.oz
end

function S:pos(label)
    if self:gone(label) then
        return 'gone'
    end
    local x, z = self:xz(label)
    return xz(x, z)
end

function S:apart(a, b)
    local ax, az = self:xz(a)
    local bx, bz = self:xz(b)
    return math.sqrt((ax - bx) * (ax - bx) + (az - bz) * (az - bz))
end

function S:off(label, x, z)
    local ax, az = self:xz(label)
    return math.sqrt((ax - x) * (ax - x) + (az - z) * (az - z))
end

function S:qlen(label)
    if self:gone(label) then
        return -1
    end
    return table.getn(self.units[label]:GetCommandQueue() or {})
end

function S:queue(label)
    if self:gone(label) then
        return 'gone'
    end
    local q = {}
    for _, c in self.units[label]:GetCommandQueue() or {} do
        table.insert(q, tostring(c.commandType))
    end
    if table.getn(q) == 0 then
        return 'empty'
    end
    return table.concat(q, ',')
end

function S:speed(label)
    local vx, vy, vz = self.units[label]:GetVelocity()
    return math.sqrt(vx * vx + vz * vz) * 10
end

function S:label_of(e)
    if not e then
        return 'none'
    end
    if IsBlip(e) then
        e = e:GetSource()
        if not e then
            return 'blip'
        end
    end
    local id = e:GetEntityId()
    for label, u in self.units do
        if not u:BeenDestroyed() and u:GetEntityId() == id then
            return label
        end
    end
    return 'other'
end

function S:adopt(label, e)
    if not e then
        return nil
    end
    if not self.units[label] then
        table.insert(self.order, label)
    end
    self.units[label] = e
    return e
end

local function weapon_of(u, k)
    if type(k) == 'string' then
        return u:GetWeaponByLabel(k)
    end
    return u:GetWeapon(k)
end

function S:target(label, i)
    local w = weapon_of(self.units[label], i)
    local t = w:GetCurrentTarget()
    if t then
        return self:label_of(t)
    end
    local p = w:GetCurrentTargetPos()
    if p then
        return 'ground@' .. xz(p[1] - self.ox, p[3] - self.oz)
    end
    return 'none'
end

function S:goal(label)
    local nav = self.units[label]:GetNavigator()
    if not nav.GetGoalPos then
        return 'no-GetGoalPos'
    end
    local g = nav:GetGoalPos()
    if not g then
        return 'none'
    end
    return xz(g[1] - self.ox, g[3] - self.oz)
end

function S:layer(label)
    return self.units[label]:GetCurrentLayer()
end

function S:state(label, st)
    return self.units[label]:IsUnitState(st) and true or false
end

local kinds = {got = 'aim', lost = 'aim', on = 'switch', off = 'switch', fire = 'fire'}

function S:heard(label, i, kind)
    local h = state[self].events[label .. i]
    if not h then
        return ''
    end
    return h[kind or 'aim']
end

function S:fired(label, i)
    local h = state[self].events[label .. i]
    if not h then
        return 0
    end
    return h.shots
end

function S:bearing(a, b)
    local ax, az = self:xz(a)
    local bx, bz = self:xz(b)
    local h = self.units[a]:GetHeading()
    local d = math.atan2(bx - ax, bz - az) - h
    while d > math.pi do
        d = d - 2 * math.pi
    end
    while d < -math.pi do
        d = d + 2 * math.pi
    end
    return math.abs(d) * 180 / math.pi
end

local function kind_of(e)
    if IsUnit(e) then
        return 'unit'
    elseif IsProp(e) then
        return 'prop'
    elseif IsProjectile(e) then
        return 'projectile'
    end
    return 'entity'
end

function S:dump(why)
    for _, label in self.order do
        local u = self.units[label]
        if not u or u:BeenDestroyed() then
            LOG(string.format('OSCDT D %s %s t=%d %s gone', self.name, why, self:t(), label))
        elseif not IsUnit(u) then
            local p = u:GetPosition()
            LOG(string.format('OSCDT D %s %s t=%d %s pos=%s y=%.3f kind=%s', self.name, why, self:t(), label,
                self:pos(label), p[2], kind_of(u)))
        else
            local ws = {}
            for i = 1, u:GetWeaponCount() do
                local okw, t = pcall(self.target, self, label, i)
                table.insert(ws, okw and t or '?')
            end
            local okq, q = pcall(self.queue, self, label)
            LOG(string.format('OSCDT D %s %s t=%d %s pos=%s q=%s w=%s spd=%.3f layer=%s dead=%s', self.name, why,
                self:t(), label, self:pos(label), okq and q or '?', table.concat(ws, ','), self:speed(label),
                u:GetCurrentLayer(), tostring(u:IsDead())))
        end
    end
end

function S:record(name, value, ok, expect)
    local named = state[self].named
    local n = (named[name] or 0) + 1
    named[name] = n
    if n > 1 then
        name = name .. '#' .. n
    end
    DT.checks = DT.checks + 1
    if not ok then
        DT.fails = DT.fails + 1
    end
    local line = string.format('OSCDT C %s %s t=%d v=%s %s expect=%s', self.name, name, self:t(), fmt(value),
        ok and 'PASS' or 'FAIL', expect)
    LOG(line)
    table.insert(DT.results, {group = self.def.group, scene = self.name, check = name, value = fmt(value), ok = ok,
        expect = expect})
    if not ok then
        self:dump(name)
    end
end

function S:listen(label, i)
    local w = weapon_of(self.units[label], i)
    local h = {aim = '', switch = '', fire = '', shots = 0}
    state[self].events[label .. i] = h
    for _, ev in {{'OnGotTarget', 'got'}, {'OnLostTarget', 'lost'}, {'OnEnableWeapon', 'on'},
                  {'OnDisableWeapon', 'off'}, {'OnFire', 'fire'}} do
        local method, word = ev[1], ev[2]
        local was = w[method]
        w[method] = function(self, a, b, c)
            local kind = kinds[word]
            h[kind] = h[kind] .. word .. ' '
            if word == 'fire' then
                h.shots = h.shots + 1
            end
            if was then
                return was(self, a, b, c)
            end
        end
    end
end

local function die(u, how)
    if how == 'game' and u.DTBase then
        u.OnKilled = u.DTBase.OnKilled
        u.OnImpact = u.DTBase.OnImpact
    elseif how == 'still' then
        local chassis = import('/lua/dualtest/chassis.lua')
        u.OnKilled = chassis.Still
        if EntityCategoryContains(categories.AIR, u) then
            u.OnImpact = chassis.Landed
        end
    end
end

function S:spawn(d)
    local label, bp, army, x, z = d[1], d[2], d[3], d[4], d[5]
    local ax, az = self.ox + x, self.oz + z
    if string.find(bp, '/') then
        local p = CreatePropHPR(bp, ax, GetTerrainHeight(ax, az), az, d.heading or 0, 0, 0)
        if not p then
            error('no prop ' .. bp)
        end
        self:adopt(label, p)
        self.born[label] = {x, z}
        LOG(string.format('OSCDT U %s %s id=%s bp=%s prop at=%s', self.name, label, p:GetEntityId(), bp, xz(x, z)))
        return p
    end
    local yaw = (d.heading or 0) * math.pi / 180
    local u = CreateUnitHPR(bp, self.armies[army], ax, GetSurfaceHeight(ax, az), az, 0, yaw, 0)
    if not u then
        error('no unit ' .. bp)
    end
    self:adopt(label, u)
    if army == 1 and DT.vision then
        u:SetIntelRadius('Vision', DT.vision)
    end
    if d.inert or (army ~= 1 and d.inert ~= false) then
        u:SetCanTakeDamage(false)
        u:SetFireState(1)
    end
    die(u, d.death)
    for _, l in d.enable or {} do
        u:SetWeaponEnabledByLabel(l, true)
    end
    for _, i in d.listen or {} do
        self:listen(label, i)
    end
    local p = u:GetPosition()
    self.born[label] = {p[1] - self.ox, p[3] - self.oz}
    LOG(string.format('OSCDT U %s %s id=%s bp=%s army=%d at=%s is=%s y=%.3f layer=%s chassis=%s', self.name, label,
        u:GetEntityId(), bp, self.armies[army], xz(x, z), xz(p[1] - self.ox, p[3] - self.oz), p[2],
        u:GetCurrentLayer(), tostring(u.DTChassis)))
    return u
end

local function value_of(S, probe)
    if type(probe) == 'function' then
        return probe(S)
    end
    return probe
end

local Act = {}
function Act.attack(S, st)
    IssueAttack({S.units[st[2]]}, S.units[st[3]])
end
function Act.attack_ground(S, st)
    IssueAttack({S.units[st[2]]}, S:at(st[3], st[4]))
end
function Act.move(S, st)
    IssueMove({S.units[st[2]]}, S:at(st[3], st[4]))
end
function Act.overcharge(S, st)
    IssueOverCharge({S.units[st[2]]}, S.units[st[3]])
end
function Act.clear(S, st)
    IssueClearCommands({S.units[st[2]]})
end
function Act.warp(S, st)
    local u = S.units[st[2]]
    local p = S:at(st[3], st[4])
    if st.keep_y then
        p[2] = u:GetPosition()[2]
    end
    if st.up then
        p[2] = p[2] + st.up
    end
    Warp(u, p)
end
function Act.kill(S, st)
    S.units[st[2]]:Kill()
end
function Act.destroy(S, st)
    S.units[st[2]]:Destroy()
end
function Act.dnt(S, st)
    S.units[st[2]]:SetDoNotTarget(st[3])
end
function Act.weapon(S, st)
    weapon_of(S.units[st[2]], st[3]):SetWeaponEnabled(st[4])
end
function Act.spawn(S, st)
    S:spawn(st[2])
end
function Act.projectile(S, st)
    local label, id, by, x, z = st[2], st[3], st[4], st[5], st[6]
    local path = DT.ProjectileId(id)
    local p
    if st.dir then
        p = S.units[by]:CreateProjectile(path, 0, 0, 0, st.dir[1], st.dir[2], st.dir[3])
    else
        p = S.units[by]:CreateProjectile(path)
    end
    if not p then
        error('no projectile ' .. path)
    end
    if x then
        local at = S:at(x, z)
        at[2] = at[2] + (st.up or 0)
        Warp(p, at)
    end
    S:adopt(label, p)
end
function Act.run(S, st)
    st[2](S)
end
function Act.check(S, st)
    local v = value_of(S, st[3])
    S:record(st[2], v, met(v, st[4]), expect_text(st[4]))
end

local Block = {}
function Block.wait(S, st, b)
    return S:t() - b.from >= st[2]
end
function Block.till(S, st, b)
    local n = S:t() - b.from
    local e = st.expect or {le = st[3]}
    if value_of(S, st[2]) then
        S:record(st.as or 'till', n, met(n, e), expect_text(e))
        return true
    end
    if n >= (st.upto or st[3]) then
        S:record(st.as or 'till', 'timeout', false, expect_text(e))
        return 'abort'
    end
    return false
end
function Block.watch(S, st, b)
    local n = S:t() - b.from
    if n > 0 then
        local v = value_of(S, st[3])
        if st[5] == 'max' then
            b.acc = b.acc and math.max(b.acc, v) or v
        elseif st[5] == 'min' then
            b.acc = b.acc and math.min(b.acc, v) or v
        else
            b.acc = (b.acc or 0) + (v and 1 or 0)
        end
    end
    if n >= st[4] then
        S:record(st[2], b.acc, met(b.acc, st[6]), expect_text(st[6]))
        return true
    end
    return false
end
function Block.each(S, st, b)
    local n = S:t() - b.from
    if n > 0 then
        st[2](S)
    end
    return n >= st[3]
end
function Block.ends_entering(S, st, b)
    local label, x, z, r, limit = st[2], st[3], st[4], st[5], st[6]
    local slack = st.slack or 0
    if type(x) == 'string' then
        x, z = S.born[x][1], S.born[x][2]
    end
    local n = S:t() - b.from
    if S:qlen(label) == 0 then
        local seen = b.seen or S:off(label, x, z)
        local before = b.before or seen
        S:record('ends.ticks', n, n <= limit, 'le:' .. limit)
        S:record('ends.off', seen, seen < r + slack, 'lt:' .. (r + slack))
        S:record('ends.off_before', before, before >= r, 'ge:' .. r)
        return true
    end
    if n >= limit then
        S:record('ends.ticks', 'timeout', false, 'le:' .. limit)
        return 'abort'
    end
    b.before = b.seen
    b.seen = S:off(label, x, z)
    return false
end

local function trace(S)
    for _, label in S.def.trace or {} do
        local u = S.units[label]
        if u and not u:BeenDestroyed() then
            local okq, q = pcall(S.queue, S, label)
            local okt, w = pcall(S.target, S, label, 1)
            local okg, g = pcall(S.goal, S, label)
            LOG(string.format('OSCDT T %s t=%d %s pos=%s q=%s w1=%s goal=%s spd=%.3f', S.name, S:t(), label,
                S:pos(label), okq and q or '?', okt and w or '?', okg and g or '?', S:speed(label)))
        end
    end
end

local function advance(S)
    local run = state[S]
    trace(S)
    while true do
        local st = run.steps[run.pc]
        if not st then
            return true
        end
        local kind = st[1]
        if Block[kind] then
            if not run.block then
                run.block = {from = S:t()}
            end
            local ok, r = pcall(Block[kind], S, st, run.block)
            if not ok then
                S:record('error.' .. run.pc, r, false, '-')
                return true
            end
            if r == 'abort' then
                return true
            end
            if not r then
                return false
            end
            run.block = nil
        else
            local f = Act[kind]
            local ok, r = pcall(function()
                if not f then
                    error('no step ' .. tostring(kind))
                end
                f(S, st)
            end)
            if not ok then
                S:record('error.' .. run.pc, r, false, '-')
                return true
            end
        end
        run.pc = run.pc + 1
    end
end

local function wet(x, z)
    return GetSurfaceHeight(x, z) > GetTerrainHeight(x, z)
end

local function site_at(cx, cz, water)
    local lo, hi = 1e9, -1e9
    for dx = -35, 65, 10 do
        for dz = -25, 25, 10 do
            local s, t = GetSurfaceHeight(cx + dx, cz + dz), GetTerrainHeight(cx + dx, cz + dz)
            if water then
                if s - t < 6 then
                    return nil
                end
                lo, hi = math.min(lo, t), math.max(hi, t)
            else
                if s ~= t then
                    return nil
                end
                lo, hi = math.min(lo, t), math.max(hi, t)
            end
        end
    end
    return hi - lo
end

local function shore_at(cx, cz)
    if wet(cx - 25, cz) or not wet(cx + 45, cz) then
        return nil
    end
    local x = -20
    while x < 40 and not wet(cx + x, cz) do
        x = x + 0.5
    end
    if x >= 40 then
        return nil
    end
    local ox = cx + x
    local lo, hi, bend = 1e9, -1e9, 0
    for dz = -25, 25, 5 do
        for dx = -35, -15, 5 do
            if wet(ox + dx, cz + dz) then
                return nil
            end
            local t = GetTerrainHeight(ox + dx, cz + dz)
            lo, hi = math.min(lo, t), math.max(hi, t)
        end
        for dx = 15, 65, 5 do
            if not wet(ox + dx, cz + dz) then
                return nil
            end
            if dx >= 35 and GetSurfaceHeight(ox + dx, cz + dz) - GetTerrainHeight(ox + dx, cz + dz) < 2 then
                return nil
            end
        end
        local e = -15
        while not wet(ox + e, cz + dz) do
            e = e + 0.5
        end
        bend = math.max(bend, math.abs(e))
    end
    if hi - lo > 8 then
        return nil
    end
    return {ox, cz, hi - lo, bend}
end

local function far(c, starts)
    for _, s in starts do
        if math.abs(s[1] - c[1]) < 100 and math.abs(s[2] - c[2]) < 100 then
            return false
        end
    end
    return true
end

local function free(c, taken)
    for _, s in taken do
        if math.abs(c[1] - s[1]) < 140 and math.abs(c[2] - s[2]) < 100 then
            return false
        end
    end
    return true
end

local function empty(x, z)
    local around = GetUnitsInRect(Rect(x - 55, z - 45, x + 85, z + 45))
    return not around or table.getn(around) == 0
end

local function by_spread(a, b)
    if a[3] ~= b[3] then
        return a[3] < b[3]
    end
    if a[1] ~= b[1] then
        return a[1] < b[1]
    end
    return a[2] < b[2]
end

local function find_sites(n, water, starts, taken)
    local w, h = ScenarioInfo.size[1], ScenarioInfo.size[2]
    local cands = {}
    for cx = 80, w - 120, 16 do
        for cz = 80, h - 90, 16 do
            if far({cx, cz}, starts) then
                local sp = site_at(cx + 0.5, cz + 0.5, water)
                if sp and sp <= (water and 30 or 8) and empty(cx, cz) then
                    table.insert(cands, {cx + 0.5, cz + 0.5, sp})
                end
            end
        end
    end
    table.sort(cands, by_spread)
    local sites = {}
    for _, c in cands do
        if free(c, taken) and table.getn(sites) < n then
            table.insert(sites, c)
            table.insert(taken, c)
            LOG(string.format('OSCDT P %s site %d %.1f %.1f spread=%.2f', water and 'water' or 'land',
                table.getn(sites), c[1], c[2], c[3]))
        end
    end
    return sites
end

local function find_shores(lanes, start_of, taken)
    local w, h = ScenarioInfo.size[1], ScenarioInfo.size[2]
    local cands = {}
    for cx = 80, w - 80, 8 do
        for cz = 80, h - 80, 8 do
            local c = shore_at(cx + 0.5, cz + 0.5)
            if c and empty(c[1], c[2]) then
                table.insert(cands, c)
            end
        end
    end
    table.sort(cands, by_spread)
    for i, lane in lanes do
        local starts = {}
        for _, a in lane.armies do
            table.insert(starts, start_of[a])
        end
        for _, c in cands do
            if not lane.shore and far(c, starts) and free(c, taken) then
                lane.shore = c
                table.insert(taken, c)
                LOG(string.format('OSCDT P shore site lane %d %.1f %.1f spread=%.2f bend=%.1f depth65=%.2f', i, c[1],
                    c[2], c[3], c[4], GetSurfaceHeight(c[1] + 65, c[2]) - GetTerrainHeight(c[1] + 65, c[2])))
            end
        end
    end
end

local function clear_site(site)
    local rect = Rect(site[1] - 40, site[2] - 30, site[1] + 70, site[2] + 30)
    for _, e in GetReclaimablesInRect(rect) or {} do
        if not IsUnit(e) and not e:BeenDestroyed() then
            e:Destroy()
        end
    end
end

local function scalars(t)
    local kept = {}
    for k, v in t do
        local kind = type(v)
        if kind == 'number' or kind == 'string' or kind == 'boolean' then
            kept[k] = v
        end
    end
    return kept
end

local function open_armies(S, def)
    local run = state[S]
    run.brains = {}
    for _, a in S.armies do
        local brain = ArmyBrains[a]
        run.brains[a] = scalars(brain)
        for _, k in {'MASS', 'ENERGY'} do
            local now, was = brain:GetEconomyStored(k), DT.stored[a][k]
            if def.income == false then
                brain:TakeResource(k, now)
            elseif now > was then
                brain:TakeResource(k, now - was)
            elseif now < was then
                brain:GiveResource(k, was - now)
            end
        end
        if def.income == false then
            for _, u in DT.starters[a] do
                if not u:BeenDestroyed() then
                    u:SetProductionActive(false)
                end
            end
        end
    end
end

local function close_armies(S)
    local run = state[S]
    for _, a in S.armies do
        local brain = ArmyBrains[a]
        SetArmyUnitCap(a, DT.caps[a])
        for _, cat in DT.restricted[a] do
            DT.lift(a, cat)
        end
        DT.restricted[a] = {}
        brain:GiveStorage('MASS', 0)
        local was, now = run.brains[a], scalars(brain)
        for k in now do
            if was[k] == nil then
                brain[k] = nil
            end
        end
        for k, v in was do
            if now[k] ~= v then
                brain[k] = v
            end
        end
        if S.def.income == false then
            for _, u in DT.starters[a] do
                if not u:BeenDestroyed() then
                    u:SetProductionActive(true)
                end
            end
        end
    end
end

local function sweep_lane(lane)
    for _, a in lane.armies do
        for _, u in ArmyBrains[a]:GetListOfUnits(categories.ALLUNITS, false, false) or {} do
            if not u:BeenDestroyed() and not DT.kept[u:GetEntityId()] then
                u:Destroy()
            end
        end
    end
    local module = import('/lua/sim/Projectile.lua')
    local made = rawget(module, 'DTMade')
    if not made then
        return
    end
    local mine = {}
    for _, a in lane.armies do
        mine[a] = true
    end
    local left = {}
    for _, p in made do
        if not p:BeenDestroyed() then
            if mine[p:GetArmy()] then
                p:Destroy()
            else
                table.insert(left, p)
            end
        end
    end
    rawset(module, 'DTMade', left)
end

local function start_scene(def, lane, site)
    clear_site(site)
    local S = setmetatable({}, Scene)
    state[S] = {pub = {name = def.name, def = def, units = {}, order = {}, born = {}, ox = site[1], oz = site[2],
        start = GetGameTick(), armies = lane.armies, brain = ArmyBrains[lane.armies[1]], site = site},
        steps = def.steps or {}, pc = 1, events = {}, named = {}, lane = lane}
    LOG(string.format('OSCDT S %s start tick=%d site=%.1f,%.1f group=%s armies=%d,%d case=%s', S.name, S.start,
        site[1], site[2], def.group, lane.armies[1], lane.armies[2], def.case or '-'))
    local ok, r = pcall(function()
        open_armies(S, def)
        for _, d in def.units or {} do
            S:spawn(d)
        end
    end)
    if not ok then
        S:record('error.setup', r, false, '-')
        state[S].pc = table.getn(state[S].steps) + 1
    end
    return S
end

local function end_scene(S)
    S:dump('end')
    LOG(string.format('OSCDT S %s end tick=%d t=%d', S.name, GetGameTick(), S:t()))
    for _, label in S.order do
        local e = S.units[label]
        if e and not e:BeenDestroyed() then
            e:Destroy()
        end
    end
    local ok, r = pcall(function()
        sweep_lane(state[S].lane)
        clear_site(S.site)
        close_armies(S)
    end)
    if not ok then
        S:record('error.cleanup', r, false, '-')
    end
    if S.def.after then
        ok, r = pcall(S.def.after, S)
        if not ok then
            S:record('error.after', r, false, '-')
        end
    end
end

local function name_lane(name, lanes)
    local h = 0
    for i = 1, string.len(name) do
        h = math.mod(h * 7 + string.byte(name, i), 997)
    end
    return math.mod(h, lanes) + 1
end

local function players()
    local list = {}
    for i, b in ArmyBrains do
        if string.find(b.Name or '', '^ARMY_%d+$') then
            table.insert(list, i)
        end
    end
    return list
end

local function load_groups()
    DT.Groups = {}
    doscript('/lua/dualtest/scenes.lua')
    local seen = {}
    DT.group = 'format'
    doscript('/lua/dualtest/format.lua')
    for _, g in DT.Groups do
        DT.group = g
        doscript('/lua/dualtest/' .. g .. '.lua')
    end
    DT.group = nil
    for _, def in DT.scenes do
        if seen[def.name] then
            table.insert(DT.results, {group = def.group, scene = def.name, check = 'error.duplicate-scene',
                value = def.name, ok = false, expect = '-'})
            LOG('OSCDT X duplicate scene ' .. def.name)
        end
        seen[def.name] = true
    end
end

local function keep_armies(armies)
    DT.kept, DT.caps, DT.stored, DT.starters, DT.restricted = {}, {}, {}, {}, {}
    for _, a in armies do
        local brain = ArmyBrains[a]
        DT.caps[a] = GetArmyUnitCap(a)
        DT.stored[a] = {MASS = brain:GetEconomyStored('MASS'), ENERGY = brain:GetEconomyStored('ENERGY')}
        DT.starters[a] = brain:GetListOfUnits(categories.ALLUNITS, false, false) or {}
        DT.restricted[a] = {}
        for _, u in DT.starters[a] do
            DT.kept[u:GetEntityId()] = true
        end
        LOG(string.format('OSCDT P army %d units=%d cap=%s mass=%.1f energy=%.1f', a, table.getn(DT.starters[a]),
            tostring(DT.caps[a]), DT.stored[a].MASS, DT.stored[a].ENERGY))
    end
    local add = AddBuildRestriction
    DT.lift = RemoveBuildRestriction
    AddBuildRestriction = function(army, cat)
        if DT.restricted[army] then
            table.insert(DT.restricted[army], cat)
        end
        return add(army, cat)
    end
end

local function queue_of(def, lanes, shores)
    if def.site == 'shore' then
        local n = table.getn(shores)
        if n == 0 then
            return nil, 'error.no-shore-site'
        end
        return shores[name_lane(def.name, n)]
    end
    local i = name_lane(def.name, table.getn(lanes))
    if def.site == 'water' and not lanes[i].water then
        return nil, 'error.no-water-site'
    end
    return i
end

function DTRun(brain)
    load_groups()
    local only = DT.only
    local armies = players()
    local lanes = {}
    for i = 1, table.getn(armies) - 1, 2 do
        table.insert(lanes, {armies = {armies[i], armies[i + 1]}})
    end
    local lane_of = {}
    for i, lane in lanes do
        lane_of[lane.armies[1]] = i
        lane_of[lane.armies[2]] = i
    end
    for a = 1, table.getn(ArmyBrains) do
        for b = a + 1, table.getn(ArmyBrains) do
            if lane_of[a] and lane_of[a] == lane_of[b] then
                SetAlliance(a, b, 'Enemy')
            else
                SetAlliance(a, b, 'Neutral')
            end
        end
    end
    while GetGameTick() < 10 do
        WaitTicks(1)
    end
    local starts, start_of = {}, {}
    for _, a in armies do
        local x, z = ArmyBrains[a]:GetArmyStartPos()
        if x then
            table.insert(starts, {x, z})
            start_of[a] = {x, z}
        end
    end
    local taken = {}
    local land = find_sites(table.getn(lanes), false, starts, taken)
    local water = find_sites(table.getn(lanes), true, starts, taken)
    local usable = math.min(table.getn(lanes), table.getn(land))
    if usable == 0 then
        table.insert(DT.results, {group = '-', scene = '-', check = 'sites', value = '0', ok = false, expect = 'gt:0'})
        DT.fails = DT.fails + 1
        DT.done = true
        LOG('OSCDT R done no sites')
        return
    end
    for i = usable + 1, table.getn(lanes) do
        lanes[i] = nil
    end
    for i = 1, usable do
        lanes[i].land = land[i]
        lanes[i].water = water[i]
    end
    find_shores(lanes, start_of, taken)
    local shores = {}
    for i = 1, usable do
        for _, site in {lanes[i].land, lanes[i].water, lanes[i].shore} do
            clear_site(site)
        end
        if lanes[i].shore then
            table.insert(shores, i)
        end
    end
    local kept = {}
    for i = 1, usable do
        table.insert(kept, lanes[i].armies[1])
        table.insert(kept, lanes[i].armies[2])
    end
    keep_armies(kept)
    local queues, solo = {}, {}
    for i = 1, usable do
        queues[i] = {}
    end
    DT.errors = {}
    local count = 0
    for _, def in DT.scenes do
        if not only or string.find(def.name, only) then
            count = count + 1
            local i, missing
            if def.solo then
                if def.site and not lanes[1][def.site] then
                    missing = 'error.no-' .. def.site .. '-site'
                else
                    i = 1
                    table.insert(solo, def)
                end
            else
                i, missing = queue_of(def, lanes, shores)
                if i then
                    table.insert(queues[i], def)
                end
            end
            if missing then
                table.insert(DT.results, {group = def.group, scene = def.name, check = missing, value = '-',
                    ok = false, expect = '-'})
            end
            for _, text in (i and def.errors) or {} do
                table.insert(DT.errors, {scene = def.name, text = text})
            end
        end
    end
    local phase = DT.phase
    local function aligned(t)
        return math.ceil(t / phase) * phase
    end
    local first = aligned(GetGameTick() + 1)
    LOG(string.format('OSCDT R start tick=%d scenes=%d lanes=%d shores=%d solo=%d fog=%s vision=%s phase=%d',
        GetGameTick(), count, usable, table.getn(shores), table.getn(solo),
        tostring(ScenarioInfo.Options and ScenarioInfo.Options.FogOfWar), tostring(DT.vision), phase))
    local plan, last = {}, first
    for i = 1, usable do
        local at = first
        for _, def in queues[i] do
            table.insert(plan, {lane = i, def = def, at = at})
            at = aligned(at + (def.budget or 130) + 5)
        end
        last = math.max(last, at)
    end
    for _, def in solo do
        table.insert(plan, {lane = 1, def = def, at = last})
        last = aligned(last + (def.budget or 130) + 5)
    end
    DT.ends = last
    LOG(string.format('OSCDT R plan ends tick=%d', last))
    local running = {}
    while true do
        local now = GetGameTick()
        local left = false
        for _, p in plan do
            if not p.started then
                left = true
                if p.at <= now and not running[p.lane] then
                    p.started = true
                    local lane = lanes[p.lane]
                    local site = lane.land
                    if p.def.site == 'water' then
                        site = lane.water
                    elseif p.def.site == 'shore' then
                        site = lane.shore
                    end
                    running[p.lane] = start_scene(p.def, lane, site)
                end
            end
        end
        for i = 1, usable do
            local S = running[i]
            if S then
                left = true
                local over = S:t() >= (S.def.budget or 130)
                if over then
                    S:record('budget', S:t(), false, 'lt:' .. (S.def.budget or 130))
                end
                if advance(S) or over then
                    end_scene(S)
                    running[i] = nil
                end
            end
        end
        if not left then
            break
        end
        WaitTicks(1)
    end
    DT.done = true
    LOG(string.format('OSCDT R done tick=%d checks=%d fails=%d', GetGameTick(), DT.checks, DT.fails))
end
