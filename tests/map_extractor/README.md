# Map Extractor controller regression fixtures

The runtime controller in `files/data/scripts/map_extractor/controller.lua` serializes cell visits and map extraction. The existing `global.lua` entry point retains the author-folder, clear-output, overwrite, and world-map settings prompts.

## Matching native executable required

These Lua files are **not a standalone fix for the original executable**. They require the rebuilt native extractor and its bounds, fog-save, texture-readiness, and output-validation changes. An older executable is detected and extraction stops with an explicit message.

The required native API is:

```lua
world.getLocalMapExtractionResult() --> {
    generation = 0,             -- increments when a delayed request actually starts
    complete = true,            -- false until that generation has no pending cells
    cells = {
        {id = "raw interior: id", success = true, message = ""},
        -- exterior IDs are "(x,y)"; IDs are not sanitized filenames
    },
}
```

The initial result is generation 0, complete, with an empty cell list. `world.extractLocalMaps(true)` remains a delayed action returning no result. Completed generations remain available for polling. `world.getExistingLocalMapIds()` must return only validated complete output pairs for interiors, and valid exterior images, using the existing filesystem stems. Interior resume validation must also match the current raw cell ID when metadata records one, and exclude ambiguous stems.

## Behavior

- Teleports are confirmed from the actual player cell. Duplicate or unrelated teleport events cannot launch duplicate extractions.
- A queued extraction must acknowledge a new native generation before its completion can be accepted. The previous result cannot satisfy a new request.
- A teleport gets two attempts, ten seconds apart. Repeated failure stops the run and reports the requested and actual cells, leaving later cells unvisited.
- A failed native extraction is recorded once and processing advances to the next cell. The final cell also needs a terminal result before completion.
- A queued native action with no acknowledgement stops after ten seconds. A started native extraction has a 120-second controller watchdog, longer than the native 30-second texture timeout.
- Cell identity uses the raw case-folded ID. Filename sanitization is used only for output lookup. Different IDs that share an output filename are each reported as failures without visiting/exporting either cell, preserving any existing file.
- Filename keys match native `LocalMapOutput::fileStem`: remove forbidden filename characters and ASCII control bytes, trim trailing periods/spaces, and use `_unnamed_cell_` when empty. These transformations never alter the raw ID in extraction results or failure reports.
- Failure checkpoints and final summaries are queued to `map-extraction-report.txt` and `map-extraction-report.json` in the selected local-map output directory. Report writes use the existing delayed native file API; write failures remain visible in the engine log.

## Run the fixtures

From the repository root:

```sh
python3 tests/map_extractor/run_lua_checks.py --output /absolute/path/lua_test_results.json
```

This uses the system `liblua5.4` to syntax-check the two changed production modules and run their actual Lua code. The fixtures simulate delayed engine actions, cell changes, render results, failures, and UI events; they also parse every generated JSON report. They cover stale generations, duplicate events, self-cell starts, zero/one/final cells, bounded teleport failures, recovery, native errors, output-name collisions, validated resume data, and preserved output prompts.

These are engine-boundary fixtures. They do not claim live OpenMW rendering, Windows execution, GPU completion behavior, or a full-modlist gameplay test.
