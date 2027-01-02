local chassis = import('/lua/dualtest/chassis.lua')

local function tell(self, text)
    if not self.DTTold then
        self.DTTold = text
    else
        self.DTTold = self.DTTold .. ', ' .. text
    end
end

TerrainHear = Class(chassis.DTLand) {
    OnPreCreate = function(self)
        tell(self, 'pre')
        chassis.DTLand.OnPreCreate(self)
    end,
    OnLayerChange = function(self, new, old)
        tell(self, new .. '<' .. old .. ' ' .. tostring(self.Layer))
        chassis.DTLand.OnLayerChange(self, new, old)
    end,
    OnTerrainTypeChange = function(self, new, old)
        tell(self, new.TypeCode .. '<' .. tostring(old and old.TypeCode))
        chassis.DTLand.OnTerrainTypeChange(self, new, old)
    end,
    OnCreate = function(self)
        tell(self, 'create')
        chassis.DTLand.OnCreate(self)
    end,
}

local DU = import('/lua/defaultunits.lua')

KeepFrameFactory = Class(DU.LandFactoryUnit) {
    OnKilled = function(self, instigator, type, overkill)
        self.UnitBeingBuilt = nil
        DU.LandFactoryUnit.OnKilled(self, instigator, type, overkill)
    end,
}
