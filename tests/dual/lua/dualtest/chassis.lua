local units = import('/lua/defaultunits.lua')
local DefaultProjectileWeapon = import('/lua/sim/DefaultWeapons.lua').DefaultProjectileWeapon

local function guns()
    local t = {}
    for i = 1, 8 do
        t['W' .. i] = Class(DefaultProjectileWeapon) {}
    end
    return t
end

DTLand = Class(units.LandUnit) {DTChassis = 'land', Weapons = guns()}
DTStructure = Class(units.StructureUnit) {DTChassis = 'structure', Weapons = guns()}
DTSub = Class(units.SubUnit) {DTChassis = 'sub', Weapons = guns()}
DTAir = Class(units.AirUnit) {DTChassis = 'air', Weapons = guns()}
