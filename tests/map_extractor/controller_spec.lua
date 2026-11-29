package.path = TEST_ROOT .. "/files/data/?.lua;" .. package.path
local Controller = require("scripts.map_extractor.controller")
local results, serializedReports = {}, {}

local function eq(actual, expected, message)
    assert(actual == expected, (message or "unexpected value") .. ": expected " .. tostring(expected) .. ", got " .. tostring(actual))
end
local function contains(text, part)
    assert(tostring(text):find(part, 1, true), "expected text to contain " .. part .. ": " .. tostring(text))
end
local function cell(id) return {id = id, isExterior = false} end

local function fixture(cells, options)
    options = options or {}
    local s = {time = 0, teleports = {}, extractions = {}, reports = {}, menus = {}, finished = {},
        native = {generation = options.generation or 0, complete = true, cells = {}},
        existing = options.existing or {}, parameters = options.parameters or {}, worldMaps = 0, tileMaps = 0,
        controls = 0, enabled = 0, clears = 0}
    local player = {cell = options.initial or cell("Original cell")}
    s.player = player
    function player:teleport(target, position)
        s.teleports[#s.teleports + 1] = {target = target, position = position}
        if options.teleportThrows then error("engine rejected teleport queue") end
        if options.autoTeleport then self.cell = target end
    end
    function player:sendEvent(name, data) s.menus[#s.menus + 1] = {name = name, data = data} end
    local world = {
        cells = cells,
        players = {player},
        getLocalMapExtractionResult = function() return s.native end,
        getOverwriteFlag = function() return options.overwrite or s.parameters["overwrite-maps"] == "true" end,
        getExistingLocalMapIds = function() return s.existing end,
        extractLocalMaps = function(onlyPlayer)
            eq(onlyPlayer, true)
            if options.extractThrows then error("native queue error") end
            s.extractions[#s.extractions + 1] = {cell = player.cell}
        end,
        saveToLocalMapDir = function(name, text)
            s.reports[#s.reports + 1] = {name = name, text = text}
            if name:match("%.json$") then serializedReports[#serializedReports + 1] = text end
        end,
        isMapExtractionActive = function() return not s.native.complete end,
        getLaunchParameters = function() return s.parameters end,
        getContentFileDir = function() return options.modDir end,
        setWorldMapOutputPath = function(path) s.worldPath = path end,
        setLocalMapOutputPath = function(path) s.localPath = path end,
        clearMapOutputDirs = function() s.clears = s.clears + 1; s.existing = {} end,
        setLaunchParameter = function(key, value) s.parameters[key] = tostring(value) end,
        enableExtractionMode = function() s.enabled = s.enabled + 1 end,
        extractWorldMap = function(...) s.worldMaps = s.worldMaps + 1; s.worldMapParameters = {...} end,
        generateTileWorldMap = function(...) s.tileMaps = s.tileMaps + 1; s.tileMapParameters = {...} end,
        pause = function(name) s.paused = name end,
    }
    if options.missingApi then world.getLocalMapExtractionResult = nil end
    s.world = world
    s.controller = Controller.new({
        world = world,
        now = function() return s.time end,
        vector3 = function(x,y,z) return {x=x,y=y,z=z} end,
        log = function() end,
        onFinished = function(report) s.finished[#s.finished + 1] = report end,
    })
    function s:tick(seconds)
        self.time = self.time + (seconds or 0)
        self.controller:update()
    end
    function s:start() self.controller:start(); self:tick() end
    function s:arrive(target)
        self.player.cell = target or self.teleports[#self.teleports].target
        self.controller:onTeleported()
    end
    function s:ack(complete, success, message, id)
        local current = self.player.cell
        self.native = {
            generation = self.native.generation + 1,
            complete = complete ~= false,
            cells = {{
                id = id or (current.isExterior and string.format("(%d,%d)", current.gridX, current.gridY) or current.id),
                success = success ~= false,
                message = message or "",
            }},
        }
    end
    function s:complete(success, message, id)
        self:ack(true, success, message, id)
        self:tick()
    end
    function s:drive()
        for _ = 1, 200 do
            local phase = self.controller.phase
            if phase == "finished" or phase == "stopped" then return end
            if phase == "teleporting" then self:arrive()
            elseif phase == "extract_queued" then self:complete()
            else self:tick() end
        end
        error("fixture did not finish")
    end
    return s
end

local function test(name, run)
    local ok, err = pcall(run)
    results[#results + 1] = {name = name, passed = ok, error = ok and nil or tostring(err)}
    print((ok and "PASS " or "FAIL ") .. name .. (ok and "" or ": " .. tostring(err)))
end

test("queued teleport and unrelated event do not extract the old cell", function()
    local s = fixture({cell("Destination")})
    s:start()
    eq(#s.teleports, 1); eq(#s.extractions, 0); eq(s.controller.processed, 0)
    s.controller:onTeleported()
    s:tick(1)
    eq(#s.extractions, 0); eq(#s.finished, 0)
end)

test("confirmed destination queues extraction exactly once despite duplicate events", function()
    local s = fixture({cell("Destination")})
    s:start(); s:arrive()
    for _=1,5 do s.controller:onTeleported(); s:tick() end
    eq(#s.extractions, 1); eq(s.controller.processed, 0)
end)

test("actual cell polling acknowledges a teleport without an event", function()
    local target = cell("Destination")
    local s = fixture({target})
    s:start(); s.player.cell = target; s:tick()
    eq(#s.extractions, 1)
end)

test("same-cell start works without teleporting or receiving an event", function()
    local target = cell("Test: Cell")
    local s = fixture({target}, {initial = cell("TEST: CELL")})
    s:start()
    eq(#s.teleports, 0); eq(#s.extractions, 1)
    s:complete(); eq(#s.finished, 0)
    s:tick(); eq(#s.finished, 1); eq(s.finished[1].succeeded, 1)
end)

test("stale completed generation cannot complete a newly queued request", function()
    local target = cell("Only cell")
    local s = fixture({target}, {initial = target, generation = 17})
    s.native.cells = {{id=target.id,success=true}}
    s:start(); s:tick(2)
    eq(s.controller.processed, 0); eq(#s.finished, 0)
    s:complete(); eq(s.controller.processed, 1)
    s:tick(); eq(s.controller.phase, "finished")
end)

test("immediate native completion after its delayed action is accepted", function()
    local target = cell("Only cell")
    local s = fixture({target}, {initial = target})
    s:start(); s:ack(true); s:tick(); s:tick()
    eq(s.controller.succeeded, 1); eq(s.controller.phase, "finished")
end)

test("native in-progress generation remains pending beyond thirty seconds", function()
    local target = cell("Slow cell")
    local s = fixture({target}, {initial = target})
    s:start(); s:ack(false); s:tick(31)
    eq(s.controller.phase, "extracting"); eq(s.controller.processed, 0)
    s.native.complete = true; s:tick()
    eq(s.controller.succeeded, 1)
end)

test("final cell is rendered before completion across several cells", function()
    local s = fixture({cell("Final"), cell("Middle"), cell("First")})
    s:start(); s:drive()
    eq(#s.extractions, 3); eq(s.controller.processed, 3); eq(#s.finished, 1)
    eq(s.extractions[3].cell.id, "Final"); eq(s.finished[1].remaining, 0)
    for _=1,4 do s:tick(); s.controller:onTeleported() end
    eq(#s.finished, 1); eq(#s.extractions, 3)
end)

test("zero cells finish without teleport or extraction", function()
    local s = fixture({})
    s:start()
    eq(#s.finished, 1); eq(#s.teleports, 0); eq(#s.extractions, 0)
    eq(s.finished[1].remaining, 0)
end)

test("two failed teleports stop without visiting the rest of the list", function()
    local s = fixture({cell("Must remain unvisited"), cell("Blocked")})
    s:start(); s:tick(10); s:tick(10)
    eq(#s.teleports, 2); eq(#s.extractions, 0); eq(s.controller.phase, "stopped")
    eq(s.finished[1].failed, 1); eq(s.finished[1].remaining, 1)
    contains(s.finished[1].reason, 'requested "blocked"')
    contains(s.finished[1].reason, 'actual "original cell"')
    eq(s.controller.outcomes["must remain unvisited"], nil)
end)

test("second teleport attempt can recover and finish", function()
    local s = fixture({cell("Destination")})
    s:start(); s:tick(10); s:arrive(); s:complete(); s:tick()
    eq(#s.teleports, 2); eq(#s.extractions, 1); eq(s.controller.phase, "finished")
end)

test("synchronous teleport queue errors are bounded and reported", function()
    local s = fixture({cell("Blocked")}, {teleportThrows = true})
    s:start(); s:tick(); s:tick()
    eq(#s.teleports, 2); eq(#s.extractions, 0); eq(s.controller.phase, "stopped")
    contains(s.finished[1].reason, "engine rejected teleport queue")
end)

test("failed native extraction advances once and never masquerades as success", function()
    local s = fixture({cell("Next"), cell("Broken")})
    s:start(); s:arrive(); s:complete(false, "Rejected invalid bounds")
    eq(s.controller.processed, 1); eq(s.controller.succeeded, 0); eq(#s.controller.failures, 1)
    for _=1,4 do s.controller:onTeleported() end
    eq(s.controller.processed, 1); eq(#s.extractions, 1)
    s:drive()
    eq(#s.extractions, 2); eq(s.finished[1].succeeded, 1); eq(s.finished[1].failed, 1)
    contains(s.finished[1].failures[1].message, "Rejected invalid bounds")
    for _, report in ipairs(s.reports) do
        assert(report.name:match("%.txt$") or report.name:match("%.json$"))
    end
end)

test("a missing requested native result is a recorded failure", function()
    local target = cell("Wanted: Cell")
    local s = fixture({target}, {initial = target})
    s:start(); s:complete(true, "", "Wanted Cell"); s:tick()
    eq(s.finished[1].succeeded, 0); eq(s.finished[1].failed, 1)
    contains(s.finished[1].failures[1].message, "omitted")
end)

test("duplicate native result rows cannot count success twice", function()
    local target = cell("Wanted")
    local s = fixture({target}, {initial = target})
    s:start(); s:ack(true)
    s.native.cells[2] = {id="WANTED",success=true}
    s:tick(); s:tick()
    eq(s.finished[1].failed, 1); eq(s.finished[1].succeeded, 0)
end)

test("filename collisions fail both raw cells without writing or replacing either map", function()
    local s = fixture({cell("A:B"), cell("AB")}, {existing={"ab"}})
    s:start(); s:drive()
    eq(#s.extractions, 0); eq(#s.teleports, 0); eq(s.finished[1].existing, 0)
    eq(s.finished[1].succeeded, 0); eq(s.finished[1].failed, 2)
    eq(s.controller.outcomes["a:b"], "failed"); eq(s.controller.outcomes["ab"], "failed")
    eq(s.finished[1].failures[1].stage, "output_identity")
    eq(s.finished[1].failures[2].stage, "output_identity")
    eq(s.existing[1], "ab")
end)

test("new filename collisions are rejected even when no previous map exists", function()
    local s = fixture({cell("A:B"), cell("AB")}, {overwrite=true})
    s:start(); s:drive()
    eq(#s.extractions, 0); eq(#s.teleports, 0); eq(s.finished[1].failed, 2)
end)

test("native control stripping and trailing dot or space trimming cannot collide silently", function()
    for _, pair in ipairs({
        {"A.", "A"}, {"A ", "A"}, {"A . . ", "A"},
        {"A\nB", "AB"}, {"A\0B", "AB"}, {"A\31B", "AB"},
        {"\1\31", "_unnamed_cell_"}, {"...  ", "_unnamed_cell_"},
        {"/?", "_unnamed_cell_"},
    }) do
        local s = fixture({cell(pair[1]), cell(pair[2])}, {overwrite=true})
        s:start(); s:drive()
        eq(#s.extractions, 0); eq(#s.teleports, 0)
        eq(s.finished[1].failed, 2); eq(s.finished[1].succeeded, 0)
        eq(s.finished[1].failures[1].stage, "output_identity")
        eq(s.finished[1].failures[2].stage, "output_identity")
    end
end)

test("validated existing filenames retain resume skipping", function()
    local s = fixture({cell('A:B/C\\D*E?F"G<H>I|J')}, {existing={"abcdefghij"}})
    s:start()
    eq(s.controller.phase, "finished"); eq(s.finished[1].existing, 1)
    eq(#s.extractions, 0); eq(#s.teleports, 0)
end)

test("resume keys use native control stripping and trailing character rules", function()
    for _, item in ipairs({{"A\0\1\31B . ", "ab"}, {"...  ", "_unnamed_cell_"}}) do
        local s = fixture({cell(item[1])}, {existing={item[2]}})
        s:start()
        eq(s.controller.phase, "finished"); eq(s.finished[1].existing, 1)
        eq(#s.extractions, 0); eq(#s.teleports, 0)
    end
end)

test("native filename normalization never changes raw extraction identity", function()
    local target = cell("A\1B. ")
    local s = fixture({target}, {initial=target})
    s:start(); s:drive()
    eq(s.finished[1].succeeded, 1)
    eq(s.controller.outcomes["a\1b. "], "completed")
    eq(s.controller.outcomes["ab"], nil)
end)

test("overwrite mode does not pre-skip existing maps", function()
    local s = fixture({cell("Existing")}, {existing={"existing"}, overwrite=true})
    s:start(); s:drive()
    eq(#s.extractions, 1); eq(s.finished[1].existing, 0)
end)

test("duplicate raw IDs differing only in case are processed once", function()
    local s = fixture({cell("Repeat"), cell("REPEAT")})
    s:start(); s:drive()
    eq(#s.extractions, 1); eq(s.finished[1].duplicates, 1); eq(s.finished[1].processed, 2)
end)

test("exterior identity and teleport coordinates preserve grid positions", function()
    local exterior = {isExterior=true, gridX=-3, gridY=7, id="irrelevant"}
    local s = fixture({exterior})
    s:start()
    local pos = s.teleports[1].position
    eq(pos.x, -3*8192+4096); eq(pos.y, 7*8192+4096); eq(pos.z, 0)
    s:drive(); eq(s.controller.outcomes["(-3,7)"], "completed")
end)

test("old executable without the result API stops explicitly", function()
    local s = fixture({cell("Only")}, {missingApi=true})
    s:start()
    eq(s.controller.phase, "stopped"); eq(#s.teleports, 0); eq(#s.extractions, 0)
    contains(s.finished[1].reason, "matching repaired Map Extractor executable")
end)

test("unacknowledged delayed extraction stops instead of queueing another", function()
    local target = cell("Stalled")
    local s = fixture({cell("Unvisited"), target}, {initial=target})
    s:start(); s:tick(10)
    eq(s.controller.phase, "stopped"); eq(#s.extractions, 1); eq(s.finished[1].remaining, 1)
    contains(s.finished[1].reason, "did not acknowledge")
end)

test("a replaced native generation is not accepted as this request", function()
    local target = cell("Only")
    local s = fixture({target}, {initial=target})
    s:start(); s:ack(true); s:ack(true); s:tick()
    eq(s.controller.phase, "stopped"); eq(s.finished[1].succeeded, 0)
    contains(s.finished[1].reason, "Unexpected native extraction generation")
end)

test("native safety timeout stops while retaining remaining cells", function()
    local target = cell("Stalled")
    local s = fixture({cell("Unvisited"), target}, {initial=target})
    s:start(); s:ack(false); s:tick(120)
    eq(s.controller.phase, "stopped"); eq(s.finished[1].remaining, 1)
end)

test("unexpected player movement prevents accepting a render for another cell", function()
    local target = cell("Wanted")
    local s = fixture({target}, {initial=target})
    s:start(); s:ack(true)
    s.player.cell = cell("Other")
    s:tick()
    eq(s.controller.phase, "stopped"); eq(s.finished[1].succeeded, 0)
end)

test("malformed cell enumeration is reported and valid cells still run", function()
    local s = fixture({cell("Valid"), {isExterior=false}})
    s:start(); s:drive()
    eq(s.finished[1].failed, 1); eq(s.finished[1].succeeded, 1)
    eq(s.finished[1].processed, 2); eq(s.finished[1].failures[1].stage, "enumeration")
end)

test("native failure reports preserve quotes and control characters as valid JSON", function()
    local target = cell('Cell "quoted"\nnext')
    local s = fixture({target}, {initial=target})
    s:start(); s:complete(false, 'Bad "mesh"\\file\r\nreason\twith tab'); s:tick()
    eq(s.finished[1].failed, 1)
    local text = s.reports[#s.reports-1].text
    contains(text, '\\nnext'); contains(text, '\\r\\nreason')
end)

test("native API exceptions stop safely rather than running ahead", function()
    local target = cell("Only")
    local s = fixture({target}, {initial=target})
    s:start()
    s.world.getLocalMapExtractionResult = function() error("broken native API") end
    s:tick()
    eq(s.controller.phase, "stopped"); eq(s.finished[1].succeeded, 0)
end)

test("native queue exceptions do not trigger stale-cell extraction loops", function()
    local target = cell("Only")
    local s = fixture({target}, {initial=target, extractThrows=true})
    s:start()
    eq(s.controller.phase, "stopped"); eq(s.finished[1].failed, 1)
end)

-- Exercise the actual global.lua entry point and realTimer with engine-boundary mocks.
local function globalFixture(cells, options)
    local s = fixture(cells, options)
    package.loaded["openmw.world"] = s.world
    package.loaded["openmw.util"] = {
        vector3 = function(x,y,z) return {x=x,y=y,z=z} end,
        color = {rgb = function(r,g,b) return {r=r,g=g,b=b} end},
    }
    package.loaded["openmw.core"] = {getRealTime = function() return s.time end}
    package.loaded["openmw.async"] = {
        newUnsavableSimulationTimer = function(_, _, callback) s.boot = callback end,
    }
    package.loaded["openmw.types"] = {Player = {
        CONTROL_SWITCH = setmetatable({}, {__index=function(_,key) return key end}),
        setControlSwitch = function(_, _, enabled) eq(enabled,false); s.controls=s.controls+1 end,
    }}
    package.loaded["scripts.map_extractor.realTimer"] = nil
    s.entry = assert(loadfile(TEST_ROOT .. "/files/data/scripts/map_extractor/global.lua"))()
    function s:updateGlobal(count)
        for _=1,(count or 1) do self.time=self.time+0.1; self.entry.engineHandlers.onUpdate() end
    end
    function s:button(yes) self.entry.eventHandlers[yes and "builtin:map_extractor:yesBtn" or "builtin:map_extractor:noBtn"]() end
    function s:lastMenu() return self.menus[#self.menus].data end
    s.boot()
    return s
end

test("global UI retains author-folder selection and runs each world-map stage once", function()
    local s = globalFixture({}, {modDir="F:/Mods/Advanced World Map"})
    contains(s:lastMenu().line1, 'Found "Advanced World Map"')
    s:button(true); s:updateGlobal(8)
    eq(s.worldPath, "F:/Mods/Advanced World Map/textures/advanced_world_map/custom/")
    eq(s.localPath, "F:/Mods/Advanced World Map/textures/advanced_world_map/local/")
    eq(s.worldMaps, 1); eq(s.tileMaps, 1); eq(s.controls, 7); eq(s.enabled, 1)
    eq(s:lastMenu().line1, "Map extraction complete.")
end)

test("global UI retains declining clear and overwrite with existing-map resume", function()
    local s = globalFixture({cell("Existing")}, {existing={"existing"}})
    contains(s:lastMenu().line1, "delete")
    s:button(false); contains(s:lastMenu().line1, "overwrite")
    s:button(false); s:updateGlobal(8)
    eq(s.clears,0); eq(#s.extractions,0); eq(s.parameters["overwrite-maps"],nil)
    contains(s:lastMenu().line2,"1 existing")
end)

test("global overwrite selection still sets the existing native launch parameter", function()
    local s = globalFixture({}, {existing={"existing"}})
    s:button(false); s:button(true); s:updateGlobal(8)
    eq(s.parameters["overwrite-maps"],"true"); eq(s.tileMaps,1)
end)

test("global stop message is shown even when native extraction is still active", function()
    local target=cell("Stalled")
    local s = globalFixture({target}, {initial=target})
    s:updateGlobal(1)
    eq(#s.extractions,1)
    s.native={generation=1,complete=false,cells={}}
    s.time=121
    s:updateGlobal(1)
    eq(s:lastMenu().line1,"Map extraction stopped."); eq(s.tileMaps,0)
    contains(s:lastMenu().line3,"safety timeout")
end)

test("global refuses an old executable and never presents complete", function()
    local s=globalFixture({cell("Only")},{missingApi=true})
    s:updateGlobal(4)
    eq(s:lastMenu().line1,"Map extraction stopped."); eq(s.tileMaps,0); eq(#s.extractions,0)
end)

test("global failure summary remains visible after tile-map generation", function()
    local target=cell("Rejected")
    local s=globalFixture({target},{initial=target})
    s:updateGlobal(1)
    s.native={generation=1,complete=true,cells={{id="rejected",success=false,message="invalid bounds"}}}
    s:updateGlobal(8)
    eq(s:lastMenu().line1,"Map extraction finished with errors.")
    contains(s:lastMenu().line2,"1 failed"); eq(s.tileMaps,1)
end)

local function q(value)
    return '"' .. tostring(value):gsub('[%z\1-\31\\"]',function(c)
        if c=='"' then return '\\"' end
        if c=='\\' then return '\\\\' end
        return string.format('\\u%04x',c:byte())
    end) .. '"'
end
local entries, reports, passed = {}, {}, 0
for _, result in ipairs(results) do
    if result.passed then passed=passed+1 end
    entries[#entries+1]='{"name":'..q(result.name)..',"pass":'..tostring(result.passed)
        ..',"error":'..(result.error and q(result.error) or "null")..'}'
end
for _, report in ipairs(serializedReports) do reports[#reports+1]=q(report) end
local output=assert(io.open(TEST_OUTPUT,"w"))
output:write('{"total":',#results,',"passed":',passed,',"tests":[',table.concat(entries,","),
    '],"serializedReports":[',table.concat(reports,","),']}\n')
output:close()
