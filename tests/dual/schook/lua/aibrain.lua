do
    local dt_OnCreateHuman = AIBrain.OnCreateHuman
    AIBrain.OnCreateHuman = function(self, planName)
        dt_OnCreateHuman(self, planName)
        if self:GetArmyIndex() == 1 then
            local brain = self
            ForkThread(function()
                doscript('/lua/dualtest/harness.lua')
                DTRun(brain)
            end)
        end
    end
end
