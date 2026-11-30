local debug = require('openmw.debug')
local frames = 0

local function upgrades(on)
    return {
        waterUpgrades = on,
        weatherUpgrades = on,
        lightingUpgrades = on,
        shadowUpgrades = on,
        particleUpgrades = on,
    }
end

return {
    engineHandlers = {
        onFrame = function()
            frames = frames + 1
            if frames == 30 or frames == 60 then
                debug.toggleRenderMode(debug.RENDER_MODE.ShadowTerm)
            elseif frames == 90 or frames == 120 then
                debug.toggleRenderMode(debug.RENDER_MODE.Wireframe)
            elseif frames == 105 or frames == 135 then
                debug.takeScreenshot()
            elseif frames == 150 then
                print('Shader preparation gamma change')
                debug.applyVideo({gamma = 1.5})
            elseif frames == 180 then
                print('Shader preparation gamma unchanged')
                debug.applyVideo({gamma = 1.5})
            elseif frames == 210 then
                print('Shader preparation gamma restore')
                debug.applyVideo({gamma = 1.0})
            elseif frames == 240 then
                print('Shader preparation weather upgrades off')
                debug.applyVideo({weatherUpgrades = false})
            elseif frames == 270 then
                print('Shader preparation weather upgrades unchanged')
                debug.applyVideo({weatherUpgrades = false})
            elseif frames == 300 then
                print('Shader preparation weather upgrades on')
                debug.applyVideo({weatherUpgrades = true})
            elseif frames == 330 then
                print('Shader preparation upgrades off')
                debug.applyVideo(upgrades(false))
            elseif frames == 360 then
                print('Shader preparation upgrades unchanged')
                debug.applyVideo(upgrades(false))
            elseif frames == 390 then
                print('Shader preparation upgrades on')
                debug.applyVideo(upgrades(true))
            elseif frames == 420 then
                print('Shader preparation control passed')
            end
        end,
    },
}
