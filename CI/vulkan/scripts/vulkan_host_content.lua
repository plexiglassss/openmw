local content = require('openmw.content')

return {
    engineHandlers = {
        onContentFilesLoaded = function()
            -- This open test game does not ship Morrowind's weather-particle
            -- meshes. Its indoor fixture has no particle weather; keep these
            -- records valid without requesting assets from a commercial game.
            for _, id in ipairs({'Ashstorm', 'Blight', 'Snow', 'Blizzard'}) do
                content.weathers.records[id].particleEffect = nil
            end
        end,
    },
}
