local ScriptTask = import('/lua/sim/ScriptTask.lua').ScriptTask

local function note(self, text)
    local log = DT.tasks[self.CommandData.Key]
    table.insert(log.lines, text .. ' ' .. (GetGameTick() - log.from))
end

DTOrdersSeq = Class(ScriptTask) {
    OnCreate = function(self, data)
        ScriptTask.OnCreate(self, data)
        self.At = 1
        note(self, 'create ' .. tostring(data.Payload))
    end,

    TaskTick = function(self)
        local status = self.CommandData.Statuses[self.At]
        self.At = self.At + 1
        note(self, 'tick')
        return status
    end,

    OnDestroy = function(self)
        note(self, 'destroy')
    end,
}
