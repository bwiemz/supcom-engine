local units = import('/lua/defaultunits.lua')
local DefaultProjectileWeapon = import('/lua/sim/DefaultWeapons.lua').DefaultProjectileWeapon
local Projectile = import('/lua/sim/Projectile.lua').Projectile

local function guns()
    local t = {}
    for i = 1, 8 do
        t['W' .. i] = Class(DefaultProjectileWeapon) {}
    end
    return t
end

function Still(self)
    self.Dead = true
    self:DoUnitCallbacks('OnKilled')
end

function Landed(self)
end

DTLand = Class(units.LandUnit) {DTChassis = 'land', DTBase = units.LandUnit, Weapons = guns(), OnKilled = Still}
DTStructure = Class(units.StructureUnit) {DTChassis = 'structure', DTBase = units.StructureUnit, Weapons = guns(),
    OnKilled = Still}
DTSub = Class(units.SubUnit) {DTChassis = 'sub', DTBase = units.SubUnit, Weapons = guns(), OnKilled = Still}
DTAir = Class(units.AirUnit) {DTChassis = 'air', DTBase = units.AirUnit, Weapons = guns(), OnKilled = Still,
    OnImpact = Landed}

DTProjectile = Class(Projectile) {}
