do
    local dt_ModBlueprints = ModBlueprints
    function ModBlueprints(all)
        dt_ModBlueprints(all)
        local chassis = {
            land = {body = 'uel0201', class = 'DTLand', gun = 'MainGun'},
            structure = {body = 'ueb2101', class = 'DTStructure', gun = 'MainGun'},
            sub = {body = 'ues0203', class = 'DTSub', gun = 'Torpedo01'},
            air = {body = 'uea0101', class = 'DTAir'},
        }
        local gun_defaults = {TrackingRadius = 1, TargetCheckInterval = 3, AlwaysRecheckTarget = true,
            TargetPriorities = {'ALLUNITS'}, TargetRestrictDisallow = 'UNTARGETABLE', AboveWaterTargetsOnly = false,
            ManualFire = false, MinRadius = 0}
        local function drop(list, name)
            local kept = {}
            for _, c in list or {} do
                if c ~= name then
                    table.insert(kept, c)
                end
            end
            return kept
        end
        local function weapon_of(bp, label)
            for _, w in bp.Weapon or {} do
                if w.Label == label then
                    return w
                end
            end
        end
        local function edit(bp, spec)
            for section, fields in spec.set or {} do
                if type(fields) ~= 'table' then
                    bp[section] = fields
                else
                    bp[section] = bp[section] or {}
                    for k, v in fields do
                        bp[section][k] = v
                    end
                end
            end
            for _, c in spec.drop or {} do
                bp.Categories = drop(bp.Categories, c)
            end
            for _, c in spec.add or {} do
                bp.Categories = bp.Categories or {}
                table.insert(bp.Categories, c)
            end
        end
        DT = setmetatable({}, {__index = function() return function() end end})
        DT.Blueprint = function(id, spec)
            local kind = spec.chassis and chassis[spec.chassis]
            local base = all.Unit[kind and kind.body or spec.base]
            if not base then
                LOG('OSCDT X no base blueprint for ' .. id)
                return
            end
            local bp = table.deepcopy(base)
            bp.BlueprintId = id
            if kind then
                bp.ScriptModule = '/lua/dualtest/chassis.lua'
                bp.ScriptClass = kind.class
                local template = kind.gun and weapon_of(base, kind.gun)
                bp.Weapon = {}
                for i, fields in spec.weapons or {} do
                    local w = table.deepcopy(template)
                    for k, v in gun_defaults do
                        w[k] = type(v) == 'table' and table.deepcopy(v) or v
                    end
                    w.Label = 'W' .. i
                    for k, v in fields do
                        w[k] = v
                    end
                    bp.Weapon[i] = w
                end
            else
                for i, fields in spec.weapons or {} do
                    for k, v in fields do
                        bp.Weapon[i][k] = v
                    end
                end
            end
            edit(bp, spec)
            all.Unit[id] = bp
        end
        DT.ProjectileId = function(id)
            return '/projectiles/' .. id .. '/' .. id .. '_proj.bp'
        end
        DT.Projectile = function(id, spec)
            local base = spec.base and all.Projectile[string.lower(spec.base)]
            if spec.base and not base then
                LOG('OSCDT X no base projectile for ' .. id)
                return
            end
            local bp = base and table.deepcopy(base) or {Physics = {}}
            bp.Source = DT.ProjectileId(id)
            bp.BlueprintId = bp.Source
            if spec.script == 'base' and base then
                local module = string.gsub(string.lower(base.Source), '_proj%.bp$', '_script.lua')
                bp.ScriptModule = bp.ScriptModule or module
            else
                bp.ScriptModule = '/lua/dualtest/chassis.lua'
                bp.ScriptClass = 'DTProjectile'
            end
            edit(bp, spec)
            all.Projectile[bp.BlueprintId] = bp
        end
        DT.Groups = {}
        doscript('/lua/dualtest/scenes.lua')
        doscript('/lua/dualtest/format.lua')
        for _, g in DT.Groups do
            doscript('/lua/dualtest/' .. g .. '.lua')
        end
        DT = nil
    end
end
