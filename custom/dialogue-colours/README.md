# Configurable dialogue and journal colours

Dialogue colour settings are available under **Options → Custom → Dialogue colours**.
The 2026-11-29 repair builds on cumulative RC1 commit `e303da0998b47aaa1a9dfade95faa11845a9b7d5`,
including the accepted lighting, interior-map and saved-AI-target fixes.

## What changes

- Ordinary dialogue follows the current system/theme font colour by default.
- Your selected topic/question headings, such as "Haldenshore" and "latest rumors", use soft cyan.
  This also applies to other response headings, such as persuasion/service headings.
- Your selected replies remain in the current conversation history, above the following NPC response.
  This is enabled by default and has a separate soft-cyan colour setting.
- **Items added** and **Items removed** have separate colour settings.
- **Stat changes (positive or zero)** retain the existing light-blue default and any saved custom stat colour.
- **Stat changes (negative)** have a separate soft-red default (RGB 242, 92, 82).
- Recognised stage directions, actions and sensory descriptions in dialogue use lavender.
- Journal-update notices use neutral grey.
- Recognised narration in the journal uses a separate dark purple for readability on paper.

Existing topic links, their hover/pressed colours, numbered choices, normal journal text, journal
font sizes/alignment, authored wording and dialogue result scripts retain their existing behaviour.
This feature changes presentation; it does not add notifications for stat changes that were silent.

## Install

1. Close OpenMW and its launcher.
2. Keep a copy of your current engine folder so the whole engine update can be rolled back together.
3. Copy the supplied engine files into that engine folder and allow matching files to be replaced.
   Include **defaults.bin and resources**, not just openmw.exe: they contain the new defaults and labels.
4. Start the game using the updated openmw.exe. Open **Options → Custom → Dialogue colours**.

Keep your current openmw.cfg, settings.cfg, mods and saves. This package contains no game plugin.
It does not replace your separately installed frame-generation version.dll, openmw_fg.ini or its settings.

## Configure

The feature is enabled by default. **Use theme colour for normal dialogue** is also enabled by default.
Leave it enabled to retain the colour you already like, including theme changes.

Choose one of ten text types and adjust Red, Green and Blue from 0 to 255 in one-unit steps.
Select **Your topics/questions** to change the headings independently of NPC speech.
Select **Your selected replies** to change the text retained after you choose a reply.
The preview shows the result on a dark background, or on paper for journal narration. The reset button
restores only the selected colour. To set a custom ordinary-dialogue colour, first turn off the system-colour option.

Dialogue narration recognition and journal narration colouring have separate toggles. Turning off
the main colour feature restores the original colours. Settings persist through the normal settings.cfg mechanism.
Existing dialogue history is recoloured when the dialogue window resumes. Reopen the journal to rebuild its pages.
The section is created by the engine even if a mod provides an older settings-window layout.
Wheel over blank space, labels or buttons to scroll. Sliders, dropdowns and editable text retain
their own wheel behaviour. Native Options tabs remain separate from the Custom sections.

### Selected reply history

**Keep your selected replies in dialogue history** is on by default. Selecting a reply with
the mouse, its keyboard shortcut or a controller leaves its wording in the conversation, before the NPC's response.
The existing **Dialogue colours** page contains this toggle and its colour controls; no additional
settings page is required.

Turning the toggle off hides replies already retained and stops retaining new choices. Turning it on
again restores the replies already retained in this conversation. Choices made while it was off are
not added afterwards. The toggle operates independently of **Use dialogue colours**: disabling colours
uses the theme's ordinary dialogue colour for retained replies.

The settings are `[GUI] dialogue keep selected replies = true` and
`color dialogue player reply = 0.55 0.85 0.85 1`. The default matches the existing topic-heading cyan,
but each colour is saved and reset independently. This display feature does not create journal entries
or change dialogue results, quest scripts or the wording supplied by a mod.

## Settings-tab repair

The previous tab gave several row controls horizontal stretching without top anchoring. MyGUI
then vertically centred those controls when their parent canvas resized, causing the overlap and
missing labels in the reported screenshot. The controls now use explicit row anchors and layout
based on the available panel width and measured text. The actual production widget layout is
covered by a headless MyGUI regression, in addition to the existing text/typesetter tests.

The original `color dialogue stat` setting remains the positive/zero setting; the independent
`color dialogue stat negative` setting is new. Each colour saves and resets independently.
Adding the new choice does not change the paper background for journal narration previews.

## Recognition limits

Native inventory and journal notifications carry a category directly from the engine. Their colours therefore
do not depend on English wording. Current localised inventory, skill-notice and journal GMST templates are also
recognised for messages sent through the ordinary notification path.

Mods can put spoken dialogue, narrative descriptions and status notices into the same unlabelled text field.
For that content, recognition uses conservative English patterns and stage-direction punctuation. It is not
a language model and cannot identify every possible author-written sentence.
Explicit zero deltas, including `-0`, share the positive colour. A decrease **to** zero remains
a loss, while an increase **from** a negative value remains a gain. An absolute result such as
“Magicka is now -5” has no stated change direction and keeps the existing stat colour. Ordinary references to a skill,
item or sound should remain dialogue. The narration toggles allow these inferred descriptions to be left unchanged.

## Checks to perform in game

- Open **Options → Custom → Dialogue colours**. Check that each toggle has a readable description, the
  text-type selector and RGB tracks are separate, and the preview/help/reset controls do not overlap.
  Repeat after switching tabs or resizing the game window; scroll to any controls below the viewport.
- Select **Your topics/questions** and change its colour. Ask about "Haldenshore" or "latest rumors":
  the heading should change while the NPC response keeps your normal dialogue colour.
- Select a reply with a number key and another with the mouse. Each selected wording should remain
  once in the history before the NPC response, using **Your selected replies**. Change that colour,
  then toggle reply history off and on to check that retained replies hide and reappear. A choice made
  while history retention is off should stay absent when the toggle is re-enabled.
- Repeat a conversation that awards an item and a journal entry. The NPC speech should keep its familiar colour;
  the inventory notice should be green and the journal notice grey.
- Try a conversation that explicitly prints a stat gain or loss. Gains and zero changes should use the positive/zero colour; losses should use the negative colour.
- Check a recognised direction such as `[Ariela coughs.]` and a sound description. Its prose should be coloured;
  any topic link inside it must still be clickable and keep its existing link colour.
- Open an existing journal entry with sensory or action narration. Check readability, topic links, page edges,
  and your chosen journal font size/alignment.
- Change a colour, close the settings and reopen the relevant window. Restart once to check persistence.
- Turn the feature off and confirm the original dialogue/journal appearance returns.

Automated tests exercise the real typesetter, colour selection, UTF-8/text preservation, link hit tests,
wrapping/justification, classification examples and negatives, and settings defaults/save/reload. The build
also runs the existing component/engine regression suites before packaging. CI is not an in-game visual test.

For rollback, restore the previous complete engine files together, including defaults.bin/resources. The added
settings can remain in settings.cfg; they do not alter plugins or saves.
