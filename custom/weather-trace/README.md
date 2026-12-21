# Weather execution diagnostic (temporary branch)

Base: 2b35648a03f045cdbf0adbeff455d01bdb1ad957 (openmw-0.52-rc1-custom).

Use the diagnostic Windows distribution with the existing configuration and a backup copy of the save. No added plugin or configuration setting is required. Weather tracing is enabled in this diagnostic branch. Search openmw.log for [WeatherTrace].

REQUEST: explicit ChangeWeather or ModRegion calls, all regions, including console, named MWScript, dialogue INFO/actor and Lua source frames. Identical calls are coalesced per source/arguments/region for one second; the first is logged immediately and later rows count calls since the last row. A final suppressed tail is not flushed. Native calls without attribution are labeled native/unattributed. Invalid MWScript region names still follow the original error path.

ROLL: the existing random draw and selected weather (no extra RNG calls); SELECT records the region, whether it was cached or newly selected, and why. TIMER records scheduled invalidation. TRANSITION records actual start, queue, completion and fast-forward. LOAD records the restored save weather state.

To reproduce, start OpenMW, load the save, clear West Gash, Bitter Coast and Ascadian Isles through the console, allow the transition to finish, then walk normally without rest or wait until weather returns. Include the entire openmw.log, not only the last error section. The diagnostic branch does not change weather probabilities, selection, timing, transitions or saved format.

Limitations: Lua stack names depend on debug metadata; unnamed native calls remain unattributed. The log is event-oriented, not a history of weather requests prior to installing this build. Very short bursts of duplicate requests may not have their total counts represented. This is not a fix for any mod. No game validation is implied by a successful build.
