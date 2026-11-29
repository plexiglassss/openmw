-- Serial cell extraction. A queued teleport/action is not evidence that it finished.
-- This module requires the matching native getLocalMapExtractionResult API.
local Controller = {}
Controller.__index = Controller

local MAX_TELEPORT_ATTEMPTS = 2
local TELEPORT_TIMEOUT = 10
local ACTION_START_TIMEOUT = 10
local EXTRACTION_TIMEOUT = 120 -- native rendering has its own shorter timeout
local MAX_SELECTIONS_PER_UPDATE = 128

local function finite(value)
    return type(value) == "number" and value == value and value ~= math.huge and value ~= -math.huge
end

local function identity(cell)
    if not cell then return nil end
    if cell.isExterior then
        local x, y = cell.gridX, cell.gridY
        if not finite(x) or not finite(y) or x % 1 ~= 0 or y % 1 ~= 0 then return nil end
        return string.format("(%d,%d)", x, y)
    end
    if type(cell.id) ~= "string" or cell.id == "" then return nil end
    return cell.id:lower()
end

local function outputKey(id)
    -- Match LocalMapOutput::fileStem exactly; never use this as a cell identity.
    local key = id:gsub('[%z\1-\31/\\:*?"<>|]', ''):gsub('[%. ]+$', '')
    return key ~= "" and key or "_unnamed_cell_"
end

local function quoted(value)
    return '"' .. tostring(value):gsub('[%z\1-\31\\"]', function(c)
        if c == '"' then return '\\"' end
        if c == '\\' then return '\\\\' end
        return string.format('\\u%04x', c:byte())
    end) .. '"'
end

local function oneLine(value)
    return tostring(value):gsub("\r", "\\r"):gsub("\n", "\\n")
end

function Controller.new(options)
    local self = setmetatable({}, Controller)
    self.world = assert(options.world)
    self.now = assert(options.now)
    self.vector3 = assert(options.vector3)
    self.onProgress = options.onProgress or function() end
    self.onFinished = options.onFinished or function() end
    self.log = options.log or print
    self.phase = "idle"
    self.total = 0
    self.index = 0
    self.processed = 0
    self.succeeded = 0
    self.existing = 0
    self.duplicates = 0
    self.failures = {}
    self.outcomes = {}
    self.existingKeys = {}
    self.outputOwners = {}
    self.candidates = {}
    self.finishedNotified = false
    return self
end

function Controller:player()
    return self.world.players[1]
end

function Controller:actualId()
    local ok, id = pcall(function() return identity(self:player().cell) end)
    return ok and id or nil
end

function Controller:readResult()
    local ok, result = pcall(self.world.getLocalMapExtractionResult)
    if not ok then return nil, tostring(result) end
    if type(result) ~= "table" or not finite(result.generation) or result.generation < 0
            or result.generation % 1 ~= 0 or type(result.complete) ~= "boolean"
            or type(result.cells) ~= "table" then
        return nil, "Invalid native extraction result"
    end
    return result
end

function Controller:summary()
    return {
        status = self.phase,
        total = self.total,
        processed = self.processed,
        succeeded = self.succeeded,
        existing = self.existing,
        duplicates = self.duplicates,
        failed = #self.failures,
        remaining = math.max(0, self.total - self.processed),
        failures = self.failures,
        reason = self.stopReason,
        pending = self.pending and self.pending.id or nil,
    }
end

function Controller:writeReport()
    local report = self:summary()
    local lines = {
        "Map Extractor run report",
        "Status: " .. report.status,
        string.format("Cells: %d total; %d processed; %d completed; %d existing; %d duplicate entries; %d failed; %d remaining.",
            report.total, report.processed, report.succeeded, report.existing,
            report.duplicates, report.failed, report.remaining),
    }
    if report.reason then lines[#lines + 1] = "Stopped: " .. oneLine(report.reason) end
    if report.pending then lines[#lines + 1] = "Pending: " .. oneLine(report.pending) end
    lines[#lines + 1] = ""
    lines[#lines + 1] = "Failed cells:"
    local failuresJson = {}
    for _, failure in ipairs(self.failures) do
        lines[#lines + 1] = string.format("[%s] #%d %s: %s", failure.stage,
            failure.index or 0, oneLine(failure.cell), oneLine(failure.message))
        local fields = {
            '"cell":' .. quoted(failure.cell),
            '"index":' .. tostring(failure.index or 0),
            '"stage":' .. quoted(failure.stage),
            '"message":' .. quoted(failure.message),
        }
        if failure.actual then fields[#fields + 1] = '"actual":' .. quoted(failure.actual) end
        if failure.attempts then fields[#fields + 1] = '"attempts":' .. tostring(failure.attempts) end
        failuresJson[#failuresJson + 1] = "{" .. table.concat(fields, ",") .. "}"
    end
    if #self.failures == 0 then lines[#lines + 1] = "None recorded." end
    local json = string.format(
        '{"schema":1,"status":%s,"total":%d,"processed":%d,"succeeded":%d,"existing":%d,"duplicates":%d,"failed":%d,"remaining":%d,"reason":%s,"failures":[%s]}\n',
        quoted(report.status), report.total, report.processed, report.succeeded,
        report.existing, report.duplicates, report.failed, report.remaining,
        report.reason and quoted(report.reason) or "null", table.concat(failuresJson, ","))
    if type(self.world.saveToLocalMapDir) == "function" then
        for _, item in ipairs({
            {"map-extraction-report.txt", table.concat(lines, "\n") .. "\n"},
            {"map-extraction-report.json", json},
        }) do
            local ok, err = pcall(self.world.saveToLocalMapDir, item[1], item[2])
            if not ok then self.log("Unable to queue extraction report: " .. tostring(err)) end
        end
    end
end

function Controller:notifyProgress()
    self.onProgress(self:summary())
end

function Controller:finish(stopped, reason)
    if self.finishedNotified then return end
    self.phase = stopped and "stopped" or "finished"
    self.stopReason = reason
    self.finishedNotified = true
    self:writeReport()
    self:notifyProgress()
    self.onFinished(self:summary())
end

function Controller:recordFailure(stage, message, actual)
    local pending = self.pending
    self.failures[#self.failures + 1] = {
        cell = pending and pending.id or "<controller>",
        index = pending and pending.index or 0,
        stage = stage,
        message = tostring(message),
        actual = actual,
        attempts = pending and pending.attempts or nil,
    }
    self.log(string.format('Map extraction failed [%s] "%s": %s', stage,
        oneLine(self.failures[#self.failures].cell), oneLine(message)))
end

function Controller:terminal(success, message)
    if not self.pending then return end
    self.outcomes[self.pending.id] = success and "completed" or "failed"
    self.processed = self.processed + 1
    if success then
        self.succeeded = self.succeeded + 1
    else
        self:recordFailure("extraction", message or "Native extraction failed", self:actualId())
    end
    self.pending = nil
    self.phase = "select"
    self:notifyProgress()
    if not success then self:writeReport() end
end

function Controller:stopPending(stage, message)
    if self.pending then
        self:recordFailure(stage, message, self:actualId() or "<unavailable>")
        self.outcomes[self.pending.id] = "failed"
        self.processed = self.processed + 1
        self.pending = nil
    end
    self:finish(true, message)
end

function Controller:start()
    if self.phase ~= "idle" then return end
    if type(self.world.getLocalMapExtractionResult) ~= "function" then
        self:finish(true, "This controller requires the matching repaired Map Extractor executable (native extraction result API is missing).")
        return
    end
    local ok, total = pcall(function() return #self.world.cells end)
    if not ok then self:finish(true, "Unable to enumerate cells: " .. tostring(total)); return end
    self.total, self.index = total, total

    -- Build identities once. Output-name collisions cannot become identity collisions.
    for index = 1, total do
        local success, cell, id = pcall(function()
            local candidate = self.world.cells[index]
            return candidate, identity(candidate)
        end)
        if success and id then
            local key = outputKey(id)
            self.candidates[index] = {cell = cell, id = id, index = index, key = key, attempts = 0}
            local owner = self.outputOwners[key]
            if owner and owner ~= id then self.outputOwners[key] = false
            elseif owner == nil then self.outputOwners[key] = id end
        else
            self.candidates[index] = {id = "<cell #" .. index .. ">", index = index,
                error = success and "Cell has no valid identity" or tostring(cell)}
        end
    end
    if not self.world.getOverwriteFlag() then
        for _, id in pairs(self.world.getExistingLocalMapIds() or {}) do
            self.existingKeys[tostring(id):lower()] = true
        end
    end
    self.phase = "select"
    self:notifyProgress()
end

function Controller:queueExtraction()
    if not self.pending then return end
    local actual = self:actualId()
    if actual ~= self.pending.id then
        self:stopPending("teleport", 'Requested "' .. self.pending.id .. '" but player is in "' .. (actual or "<unavailable>") .. '"')
        return
    end
    local result, err = self:readResult()
    if not result then self:stopPending("extraction", err); return end
    if not result.complete then
        self:stopPending("extraction", "A previous native extraction is still active; refusing to overwrite its state")
        return
    end
    self.pending.generation = result.generation
    self.pending.startedAt = self.now()
    self.phase = "extract_queued"
    local ok, errorMessage = pcall(self.world.extractLocalMaps, true)
    if not ok then
        self:stopPending("extraction", "Unable to queue extraction: " .. tostring(errorMessage))
    end
end

function Controller:requestTeleport()
    local pending = self.pending
    pending.attempts = pending.attempts + 1
    pending.requestedAt = self.now()
    pending.queueError = nil
    self.phase = "teleporting"
    self.log(string.format('Teleporting to cell #%d: "%s" (attempt %d/%d)',
        pending.index, oneLine(pending.id), pending.attempts, MAX_TELEPORT_ATTEMPTS))
    local ok, err = pcall(function()
        local position = pending.cell.isExterior
            and self.vector3(pending.cell.gridX * 8192 + 4096, pending.cell.gridY * 8192 + 4096, 0)
            or self.vector3(0, 0, 0)
        self:player():teleport(pending.cell, position)
    end)
    if not ok then pending.queueError = tostring(err) end
end

function Controller:selectNext()
    for _ = 1, MAX_SELECTIONS_PER_UPDATE do
        if self.index < 1 then self:finish(false); return end
        local candidate = self.candidates[self.index]
        self.index = self.index - 1
        self.pending = candidate
        if candidate.error then
            self:recordFailure("enumeration", candidate.error)
            self.processed = self.processed + 1
            self.pending = nil
            self:writeReport()
        elseif self.outcomes[candidate.id] then
            self.duplicates = self.duplicates + 1
            self.processed = self.processed + 1
            self.pending = nil
        elseif self.outputOwners[candidate.key] == false then
            self:recordFailure("output_identity", 'Different cell IDs share output filename "'
                .. candidate.key .. '"; existing files were preserved and neither cell was exported')
            self.outcomes[candidate.id] = "failed"
            self.processed = self.processed + 1
            self.pending = nil
            self:writeReport()
        elseif self.existingKeys[candidate.key] and self.outputOwners[candidate.key] == candidate.id then
            self.outcomes[candidate.id] = "existing"
            self.existing = self.existing + 1
            self.processed = self.processed + 1
            self.pending = nil
        else
            if self:actualId() == candidate.id then self:queueExtraction()
            else self:requestTeleport() end
            self:notifyProgress()
            return
        end
    end
    self:notifyProgress()
end

function Controller:onTeleported()
    -- Events may be duplicated, delayed, or unrelated. Identity is the acknowledgement.
    if self.phase == "teleporting" and self.pending and self:actualId() == self.pending.id then
        self:queueExtraction()
    end
end

function Controller:update()
    if self.phase == "select" then
        self:selectNext()
    elseif self.phase == "teleporting" then
        if self:actualId() == self.pending.id then
            self:queueExtraction()
        elseif self.pending.queueError or self.now() - self.pending.requestedAt >= TELEPORT_TIMEOUT then
            if self.pending.attempts < MAX_TELEPORT_ATTEMPTS then
                self:requestTeleport()
            else
                local actual = self:actualId() or "<unavailable>"
                local reason = string.format('Teleport failed after %d attempts: requested "%s", actual "%s".',
                    self.pending.attempts, self.pending.id, actual)
                if self.pending.queueError then reason = reason .. " " .. self.pending.queueError end
                self:stopPending("teleport", reason)
            end
        end
    elseif self.phase == "extract_queued" or self.phase == "extracting" then
        if self:actualId() ~= self.pending.id then
            self:stopPending("extraction", "Player changed cells before the requested extraction completed")
            return
        end
        local result, err = self:readResult()
        if not result then self:stopPending("extraction", err); return end
        local age = self.now() - self.pending.startedAt
        if result.generation <= self.pending.generation then
            if age >= ACTION_START_TIMEOUT then
                self:stopPending("extraction", "Native extraction did not acknowledge the queued request; no subsequent cell was processed")
            end
            return
        end
        if result.generation ~= self.pending.generation + 1 then
            self:stopPending("extraction", "Unexpected native extraction generation; another request replaced the pending result")
            return
        end
        self.phase = "extracting"
        if not result.complete then
            if age >= EXTRACTION_TIMEOUT then self:stopPending("extraction", "Native extraction did not finish within the controller safety timeout") end
            return
        end
        local matched
        for _, cell in ipairs(result.cells) do
            if type(cell.id) == "string" and cell.id:lower() == self.pending.id then
                if matched then self:terminal(false, "Native result contains duplicate entries for the requested cell"); return end
                matched = cell
            end
        end
        if not matched then self:terminal(false, "Native result omitted the requested cell")
        else self:terminal(matched.success == true, matched.message) end
    end
end

return Controller
