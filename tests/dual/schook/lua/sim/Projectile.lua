DTMade = {}
do
    local dt_OnCreate = Projectile.OnCreate
    Projectile.OnCreate = function(self, inWater)
        table.insert(DTMade, self)
        dt_OnCreate(self, inWater)
    end
end
