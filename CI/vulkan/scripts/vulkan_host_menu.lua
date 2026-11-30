local menu = require('openmw.menu')
local pending = false
local frames = 0
local description = 'Vulkan fixture roundtrip'

return {
    eventHandlers = {
        VulkanHostSave = function()
            menu.saveGame(description)
        end,
        VulkanHostLoad = function()
            pending = true
            frames = 0
        end,
    },
    engineHandlers = {
        onFrame = function()
            if not pending or menu.getState() ~= menu.STATE.Running then return end
            frames = frames + 1
            if frames < 10 then return end
            for directory, slots in pairs(menu.getAllSaves()) do
                for slot, info in pairs(slots) do
                    if info.description == description then
                        pending = false
                        print('Vulkan host loading published save')
                        menu.loadGame(directory, slot)
                        return
                    end
                end
            end
        end,
    },
}
