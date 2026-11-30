local core = require('openmw.core')
local debug = require('openmw.debug')
local I = require('openmw.interfaces')
local self = require('openmw.self')
local sequence = { 'opengl', 'opengl', '@ENTRY@' }
local frames, step = 0, 0
local capture, cell, record, position

return {
    engineHandlers = {
        onFrame = function()
            frames = frames + 1
            if frames == 30 then
                cell, record, position = self.cell.name, self.recordId, self.position
                I.UI.setMode('Interface')
            end
            if frames == 85 then
                assert(self.cell.name == cell and self.recordId == record, 'Player changed')
                assert((self.position - position):length() < 1, 'Player moved')
                assert(I.UI.getMode() == 'Interface', 'Inventory closed')
                assert((debug.rendererState() == nil) == (step == 2), 'Backend differs')
                I.UI.setMode()
            end
            if frames == 90 then
                capture = debug.snapshot({ note = 'renderer-switch-' .. step })
            end
            if capture and debug.captureStatus(capture).state == 'complete' then
                print('SWITCH captured ' .. step .. ' cell=' .. self.cell.name)
                capture = nil
                step = step + 1
                if step > #sequence then
                    print('SWITCH done')
                    core.quit()
                    return
                end
                I.UI.setMode('Interface')
                print('SWITCH request ' .. sequence[step])
                debug.applyVideo({ renderer = sequence[step] })
                frames = 30
            end
        end,
    },
}
