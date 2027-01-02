local DTLand = import('/lua/dualtest/chassis.lua').DTLand

DTOrdersInit = Class(DTLand) {
    __init = function(self)
        self.inits = (self.inits or 0) + 1
    end,
    __post_init = function(self)
        self.post_inits = (self.post_inits or 0) + 1
    end,
}
