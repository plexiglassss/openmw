local storage = require('openmw.storage').playerSection('InputTest')
local function received()
    storage:set('events', (storage:get('events') or 0) + 1)
end
return {
    engineHandlers = {
        onMouseButtonPress = received,
        onMouseButtonRelease = received,
        onKeyPress = received,
        onKeyRelease = received,
    },
}
