function adopt(S, label, u)
    if not u then
        return nil
    end
    if S.units[label] ~= u then
        S.units[label] = u
        table.insert(S.order, label)
    end
    return u
end

function note(S, text)
    S.told = (S.told or '') .. text
end

function told(S)
    return S.told or ''
end

function hear(S, label, names)
    local u = S.units[label]
    for _, name in names do
        local method = name
        local was = u[method]
        u[method] = function(self, ...)
            note(S, label .. ' ' .. method .. '; ')
            if was then
                return was(self, unpack(arg))
            end
        end
    end
end

function sweep(S)
    local x, z = S.site[1], S.site[2]
    local rect = Rect(x - 45, z - 35, x + 75, z + 35)
    for _, u in GetUnitsInRect(rect) or {} do
        if not u:BeenDestroyed() then
            u:Destroy()
        end
    end
    for _, e in GetReclaimablesInRect(rect) or {} do
        if not e:BeenDestroyed() then
            e:Destroy()
        end
    end
end

function fill(S)
    for _, k in {'MASS', 'ENERGY'} do
        S.brain:GiveResource(k, 100000)
    end
end

function focus(S, label)
    local u = S.units[label]
    if not u or u:BeenDestroyed() then
        return 'gone'
    end
    return S:label_of(u:GetFocusUnit())
end

function progress(S, label)
    return S.units[label]:GetWorkProgress()
end

function built(S, label)
    local u = S.units[label]
    if not u or u:BeenDestroyed() then
        return 'gone'
    end
    if u:IsBeingBuilt() then
        return 'unfinished'
    end
    return 'done'
end

function frame_of(S, builder, label)
    local f = S.units[builder]:GetFocusUnit()
    if f then
        adopt(S, label, f)
    end
    return f ~= nil
end

function near(S, x, z, r, id)
    local ax, az = S.ox + x, S.oz + z
    local found = {}
    for _, u in GetUnitsInRect(Rect(ax - r, az - r, ax + r, az + r)) or {} do
        if not u:BeenDestroyed() and (not id or u:GetUnitId() == id) then
            table.insert(found, u)
        end
    end
    return found
end

function count(S, x, z, r, id)
    return table.getn(near(S, x, z, r, id))
end
