local core = require('openmw.core')
local input = require('openmw.input')
local ui = require('openmw.ui')
local I = require('openmw.interfaces')
local self = require('openmw.self')
local button = require('input_case').button
local storage = require('openmw.storage').playerSection('InputTest')
local function waitFrames(n)
    for _ = 1, n do coroutine.yield() end
end
local function event(command)
    local before = storage:get('events') or 0
    print('SDL_INPUT ' .. command)
    for _ = 1, 300 do
        coroutine.yield()
        if (storage:get('events') or 0) > before then
            waitFrames(3)
            return
        end
    end
    error('SDL event missing: ' .. command)
end
local function released()
    assert(not input.isActionPressed(input.ACTION.Inventory), 'inventory release latched')
end
local function openInventory()
    event(button)
    assert(I.UI.getMode() == I.UI.MODE.Interface, 'inventory did not open')
    event(button:lower())
    released()
end
local function closeInventory()
    event(button)
    assert(I.UI.getMode() == nil, 'inventory did not close')
    event(button:lower())
    released()
    assert(ui.getCursorMode() == ui.CursorMode.LOCKED, 'cursor stayed free')
end
local test = coroutine.create(function()
    waitFrames(10)
    assert(I.UI.getMode() == nil, 'fixture starts in a menu')
    for _ = 1, 10 do
        openInventory()
        closeInventory()
    end
    print('INPUT_CYCLES_OK')
    openInventory()
    event('E')
    event('e')
    assert(I.UI.getMode() == nil, 'Escape did not close inventory')
    openInventory()
    closeInventory()
    print('INPUT_ESCAPE_OK')
    openInventory()
    event('L')
    assert(self.controls.use == self.ATTACK_TYPE.NoAttack, 'inventory click triggered attack')
    event('l')
    closeInventory()
    event('E')
    event('e')
    assert(I.UI.getMode() == I.UI.MODE.MainMenu, 'menu did not open')
    event(button)
    event(button:lower())
    assert(I.UI.getMode() == I.UI.MODE.MainMenu, 'inventory changed main menu')
    event('E')
    event('e')
    assert(I.UI.getMode() == nil, 'menu did not close')
    print('INPUT_MENU_OK')
    event('C')
    event('c')
    assert(ui.getCursorMode() == ui.CursorMode.FREE, 'console did not open')
    event('R')
    event('r')
    assert(I.UI.getMode() == nil, 'inventory opened behind console')
    event('C')
    event('c')
    assert(ui.getCursorMode() == ui.CursorMode.LOCKED, 'console did not close')
    print('INPUT_CONSOLE_OK')
    for _, mode in ipairs({ui.CursorMode.FREE, ui.CursorMode.CONFINED}) do
        ui.setCursorMode(mode)
        waitFrames(3)
        event('R')
        event('r')
        assert(I.UI.getMode() == nil, 'released cursor triggered inventory')
        released()
        event('L')
        assert(not input.isActionPressed(input.ACTION.Use), 'released cursor triggered use')
        event('l')
        ui.setCursorMode(ui.CursorMode.LOCKED)
        waitFrames(3)
        event('L')
        assert(input.isActionPressed(input.ACTION.Use), 'locked cursor blocked use')
        ui.setCursorMode(mode)
        waitFrames(3)
        event('l')
        ui.setCursorMode(ui.CursorMode.LOCKED)
        waitFrames(3)
        assert(not input.isActionPressed(input.ACTION.Use), 'use release latched')
    end
    print('INPUT_CURSOR_OK')
    print('INPUT_OK')
    core.quit()
end)
return {
    engineHandlers = {
        onFrame = function()
            if coroutine.status(test) == 'dead' then return end
            local ok, err = coroutine.resume(test)
            if not ok then
                print('INPUT_FAILED', err)
                core.quit()
            end
        end,
    },
}
