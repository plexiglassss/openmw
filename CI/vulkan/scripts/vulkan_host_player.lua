local debug = require('openmw.debug')
local self = require('openmw.self')
local types = require('openmw.types')
local interfaces = require('openmw.interfaces')
local postprocessing = require('openmw.postprocessing')
local frames = 0
local origin
local savedPosition
local restored = false

return {
    engineHandlers = {
        onSave = function()
            savedPosition = self.position
            return {marker = 'vulkan-host-roundtrip', position = self.position}
        end,
        onLoad = function(data)
            if data and data.marker == 'vulkan-host-roundtrip' then
                assert((self.position - data.position):length() < 0.01, 'Player position changed during save/load')
                restored = true
                frames = 0
                print('Vulkan host restored player position')
            end
        end,
        onUpdate = function()
            frames = frames + 1
            if frames == 1 then
                interfaces.Controls.overrideMovementControls(true)
                if not restored then
                    print('Vulkan host first player update')
                    for _, shader in ipairs(postprocessing.getChain()) do
                        print('Vulkan host post technique: ' .. tostring(shader)
                            .. ' enabled=' .. tostring(shader:isEnabled()))
                    end
                end
            end
            if restored then
                self.controls.movement = 0
                if frames == 45 then
                    print('Vulkan host save/load passed')
                end
                return
            end
            if frames == 20 then
                assert(self.cell.name == 'Chamber of Initiation', 'Unexpected initial test cell')
                origin = self.position
                print('Vulkan host movement origin: ' .. tostring(origin))
            end
            self.controls.movement = frames >= 20 and frames < 80 and 0.1 or 0
            if frames >= 160 and frames < 220 then self.controls.movement = -0.1 end
            if frames == 90 then
                local delta = self.position - origin
                local moved = math.sqrt(delta.x * delta.x + delta.y * delta.y)
                assert(moved > 1, 'Player controls did not move the actor: ' .. tostring(self.position))
                print('Vulkan host movement passed: ' .. moved)
                debug.toggleRenderMode(debug.RENDER_MODE.Wireframe)
            elseif frames == 105 or frames == 135 then
                debug.takeScreenshot()
            elseif frames == 120 then
                debug.toggleRenderMode(debug.RENDER_MODE.Wireframe)
            elseif frames == 150 then
                types.Player.sendMenuEvent(self, 'VulkanHostSave', {})
            elseif frames == 230 then
                assert(savedPosition, 'The save handler was not executed')
                local delta = self.position - savedPosition
                local moved = math.sqrt(delta.x * delta.x + delta.y * delta.y)
                assert(moved > 1, 'Player did not move away from the saved position')
                print('Vulkan host moved after save: ' .. moved)
                types.Player.sendMenuEvent(self, 'VulkanHostLoad', {})
            end
        end,
    },
}
