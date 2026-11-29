local util = require("openmw.util")
local world = require("openmw.world")
local async = require("openmw.async")
local core = require("openmw.core")
local types = require("openmw.types")
local realTimer = require("scripts.map_extractor.realTimer")
local Controller = require("scripts.map_extractor.controller")

local step = 0
local controller
local finalReport
local isTilemapGenerated = false
local isTilemapQueued = false
local startedAt = 0

local function updateMenu(data)
    local player = world.players[1]
    if player then player:sendEvent("builtin:map_extractor:updateMenu", data) end
end

local function summaryLine(report)
    return string.format("%d / %d processed: %d completed, %d existing, %d failed, %d remaining",
        report.processed, report.total, report.succeeded, report.existing, report.failed, report.remaining)
end

local function showCompletionMessage()
    if (not finalReport or finalReport.status ~= "stopped") and world.isMapExtractionActive() then
        realTimer.new(1, showCompletionMessage)
        return
    end
    local headline = "Map extraction complete."
    if finalReport and finalReport.status == "stopped" then
        headline = "Map extraction stopped."
    elseif finalReport and finalReport.failed > 0 then
        headline = "Map extraction finished with errors."
    end
    updateMenu({
        line1 = headline,
        line2 = finalReport and summaryLine(finalReport) or "",
        line3 = finalReport and finalReport.reason
            or "Run details: map-extraction-report.txt in the local-map output directory.",
    })
end

local function generateTilemap()
    if isTilemapGenerated or isTilemapQueued then return end
    if world.isMapExtractionActive() then
        realTimer.new(1, generateTilemap)
        return
    end
    isTilemapQueued = true
    updateMenu({line1 = "Generating tile world map...", line2 = "The game may freeze for a while.", line3 = ""})
    realTimer.new(1, function()
        if isTilemapGenerated then return end
        local parameters = world.getLaunchParameters()
        local disableWaterAlpha = parameters["world-map-disable-water-alpha"] == "true"
        world.generateTileWorldMap(util.color.rgb(0.0941177, 0.141176, 0.129412), not disableWaterAlpha)
        isTilemapGenerated = true
        -- The native action is delayed; leave a subsequent update for it to run.
        realTimer.new(1, showCompletionMessage)
    end)
end

local function start()
    if controller then return end
    step = 4
    startedAt = core.getRealTime()
    updateMenu({line1 = "Generating world map...", line2 = "", line3 = "", btnVisibility = false})
    world.enableExtractionMode()
    realTimer.new(0, function()
        local parameters = world.getLaunchParameters()
        local pixPerCell = tonumber(parameters["world-map-pixelsPerCell"]) or 32
        local borderSize = tonumber(parameters["world-map-border"]) or 2
        local disableWaterAlpha = parameters["world-map-disable-water-alpha"] == "true"
        world.extractWorldMap(pixPerCell, borderSize, not disableWaterAlpha)
        controller = Controller.new({
            world = world,
            now = core.getRealTime,
            vector3 = util.vector3,
            onProgress = function(report)
                if report.status == "finished" or report.status == "stopped" then return end
                local elapsed = math.max(0, core.getRealTime() - startedAt)
                local remaining = report.processed > 0 and elapsed / report.processed * report.remaining or nil
                local detail = report.pending and ('Current cell: "' .. report.pending .. '"') or "Selecting next cell..."
                if remaining and not report.pending then
                    detail = string.format("Estimated time left: %d:%02d:%02d",
                        math.floor(remaining / 3600), math.floor(remaining / 60) % 60, math.floor(remaining) % 60)
                end
                updateMenu({line1 = "Generating local maps...", line2 = summaryLine(report), line3 = detail})
            end,
            onFinished = function(report)
                finalReport = report
                if report.status == "stopped" then showCompletionMessage()
                else generateTilemap() end
            end,
        })
        controller:start()
    end)
end

local function doStep()
    local advancedMapDir = world.getContentFileDir("Advanced World Map.omwscripts")
    if step == 0 and advancedMapDir then
        step = 1
        updateMenu({
            line1 = 'Found "Advanced World Map" mod. Would you like to extract map images to its directory?',
            line2 = "", line3 = "", btnVisibility = true,
        })
    elseif step <= 1 and world.getLaunchParameters()["clear-output-dirs"] ~= "true"
            and next(world.getExistingLocalMapIds() or {}) then
        step = 2
        updateMenu({
            line1 = "Existing local map textures detected. Do you want to delete them? (Recommended)",
            line2 = "", line3 = "", btnVisibility = true,
        })
    elseif step <= 2 and world.getLaunchParameters()["overwrite-maps"] ~= "true"
            and next(world.getExistingLocalMapIds() or {}) then
        step = 3
        updateMenu({
            line1 = "Existing local map textures detected. Do you want to overwrite them?",
            line2 = "", line3 = "", btnVisibility = true,
        })
    else
        start()
    end
end

async:newUnsavableSimulationTimer(0.1, function()
    world.pause("main")
    local player = world.players[1]
    for _, name in ipairs({"Controls", "Fighting", "Jumping", "Looking", "Magic", "VanityMode", "ViewMode"}) do
        types.Player.setControlSwitch(player, types.Player.CONTROL_SWITCH[name], false)
    end
    doStep()
end)

return {
    engineHandlers = {
        onUpdate = function()
            realTimer.updateTimers()
            if controller then controller:update() end
        end,
    },
    eventHandlers = {
        ["builtin:map_extractor:teleport"] = function()
            if controller then controller:onTeleported() end
        end,
        ["builtin:map_extractor:yesBtn"] = function()
            if step == 1 then
                local advancedMapDir = world.getContentFileDir("Advanced World Map.omwscripts")
                if advancedMapDir then
                    world.setWorldMapOutputPath(advancedMapDir .. "/textures/advanced_world_map/custom/")
                    world.setLocalMapOutputPath(advancedMapDir .. "/textures/advanced_world_map/local/")
                end
                doStep()
            elseif step == 2 then
                world.clearMapOutputDirs()
                doStep()
            elseif step == 3 then
                world.setLaunchParameter("overwrite-maps", true)
                start()
            end
        end,
        ["builtin:map_extractor:noBtn"] = function()
            if step == 1 or step == 2 then doStep()
            elseif step == 3 then start() end
        end,
    },
}
