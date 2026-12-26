# Keys remain assigned after saving unlocked doors and containers

## What changes

OpenMW now preserves the key assigned to an unlocked door or container when saving it. After loading that save, locking the object again still lets its intended key open it.

Previously, the save writer included the key only while the object was locked. Saving an unlocked object could therefore remove its key assignment after reload. A mod that later relocked the object would leave it locked without the intended key.

This is a general engine correction. It is always active and has no mod-specific IDs, configuration setting, or dependency on a particular locking mod.

The correction keeps the existing lock state, lock difficulty, ownership, trap and key-use rules. A script can still replace or remove an assigned key. Original format-0 content-file output is preserved, and the save format is unchanged.

## Install

1. Close OpenMW and its launcher.
2. Extract the complete Windows build into a new engine folder beside your existing installation.
3. Start the new build with your existing OpenMW user configuration and mod profile. Keep your existing saves and mod folders.

No mod replacement, new content-file entry, or merged-plugin regeneration is required. Keep the old engine folder if you want to return to the previous build.

## Existing saves

The engine preserves assignments that are present. It cannot safely reconstruct every key assignment already lost in an older save: the old data does not distinguish an accidental loss from a mod deliberately removing the key.

An already affected door needs one correction using its verified intended key. After that correction, saves made with this build retain the assignment even while the door is unlocked. Do not restore guessed keys or reset all doors.

## How to check in game

Use a separate test save and a door whose correct key is known and carried by the player. If its assignment is already missing, restore that assignment first.

1. Open the door normally using its key.
2. Save while the door is unlocked, quit, restart this build and load that save.
3. Let the existing locking mod relock the door, or use the normal console's `lock 45` command on the selected door for a controlled test.
4. Close the console and activate the door. The same carried key should unlock it.
5. Repeat the save/reload/relock cycle. The key should remain usable.

An unlocked door must remain unlocked immediately after loading; retaining its key must not relock it by itself. The same persistence correction applies to lockable containers.

## Regression coverage

Component tests use the real ESM writer and reader to cover unlocked keyed references, zero and negative remembered lock levels, removal and replacement of keys, and legacy content-format behavior. A native engine test exercises unlock, ObjectState serialization, reload and relock using the runtime CellRef implementation.

The cumulative Windows workflow runs these together with the existing component and engine suites. Its packaged XML results identify the executed tests. Automated serialization tests do not claim that a user's full modlist has been tested in a live game.
