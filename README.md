# Tyrion Cuthbert: Attorney of the Arcane – Larger Text and Quality of Life Improvements Mod

Makes the game's text easier to read on small screens such as the Steam Deck, and adds quality-of-life improvements and bug fixes.

## Features

The features are grouped as in the mod's in-game settings tab; each group can be switched off on its own (see [Configuration](#configuration)).

### Larger text (*Sizing*)

- **Dialogue, narrator and cross-examination boxes:** larger text and taller panels. The normal dialogue panel is as wide as the screen, and its background opacity is configurable.
- **Cross-examination:** *Press* and *Present* move to the top corners; the arrows sit above the panel.
- **Story images and building plans:** shrink so they stay above the taller dialogue panel.
- **Evidence menu (Clues, Spells, People) and evidence popup:** larger description, with the picture on the right and the details and *View* button beside it. The description starts below the picture, or, when there are no details, wraps around it without a gap. The popup is also wider.
- **Psychological Profile:** the description shown when you expand a profile (LB, or a click) is larger, and the panel grows so it stays readable.
- **Shrink to fit:** text that would not fit its box at the larger size is scaled down just enough to fit, but never below the game's own size.

### Text log and skipping (*Text Log*)

- **Text log:** larger, wider, normal letter spacing.
- **Skip read text:** hold LT, Ctrl or the middle mouse button, or hold the mouse on the new *skip* button on the dialogue box, to skip lines you have already read, in this or any other save and playthrough.
  - A skipped line is shown in full at once and the game moves on as if you pressed A (so skipping also turns *Autoplay* off, as A does).
  - Skipping stops at the first unread line, at choices, deductions and other interactive screens, and at cross-examination testimony.
  - Read lines are kept in `TyrionCuthbertImprovementsMod/seen_lines.txt`; lines read before this version are not in it yet.

### Controller (*Navigation*)

- **Right stick:** moves the selection like the left stick and the D-pad, wherever they do (menus, lists, the evidence grid, the investigation choice, dropdowns), including holding it to repeat. It reads the controller through XInput, as LT for skipping does; Steam Input (also on the Steam Deck) presents every controller that way.
- **Investigations:** Start opens the menus from the Examine/Talk/Move/Present/Menus choice, as in dialogue; B acts as *Back* on the *Talk* screen and as *Cancel* on the *Move* screen. Going back to the choice keeps the option you used selected (after *Move* or loading a game, the game's default).
- **Evidence menu:** Y presents the selected evidence (instead of RB), and the button icon shows Y. LB and RB switch between Clues, Spells and People, wrapping around.
- **After saving:** once the save popup closes, the saved slot is selected again, so you can move to another slot or leave the menu with a single B.
- **Hide GUI with R3:** pressing R3 again shows the hidden dialogue GUI again, and the dialogue goes on as usual. A and a click still show it too.

Keyboard and mouse controls are unchanged.

### Visibility (*Visibility*)

- **Save/Load menu:** dates are shown as `YYYY-MM-DD HH:mm` (24-hour), and the most recently saved slot is named *Save #N (latest)*, with "(latest)" in gold italics.
- **Selection border:** a gold border marks the selected Save/Load slot, evidence item and *OK*/*Cancel* button of a confirmation popup, following the selection by controller, keyboard and mouse.

### Fixes for bugs of the game (*Game Fixes*)

- **Controller navigation in menus:** the selection stays on the visible menu's buttons and wraps around within it, instead of jumping to hidden buttons behind it, where the highlight disappeared. The Save/Load slots (empty ones too) and the evidence items (as a grid, by row and column) wrap around.
- **Deductions:** A (or Enter) only advances dialogue shown over the sentence, e.g. after a wrong answer, instead of also pressing *Submit* behind it.
- **Text log:** the current line no longer disappears when you close the log.
- **Psychological Profile after Move or loading:** in investigations, a person's *Psychological Profile* bar disappeared when you used *Move* to go elsewhere and came back, or loaded a save made while it was shown, which could block progress. The mod shows it again. The game's saves have no place for this bar, so the mod remembers which saves had it in `TyrionCuthbertImprovementsMod/psych_saves.txt`; saves made before this version are not in it.
- **Menus during flashbacks:** the pause menu, the screens opened from it and the evidence menu are shown in colour instead of greyscale; the greyscale returns when they close.

### Other

- **Pause when unfocused** (*Pause in Background*): the game no longer reacts to input while another window has focus.
- **Autoplay delay:** with the game's *Autoplay* on, the mod waits longer after a line has finished before the next one starts: +1 s by default, from *Game default* up to +5 s in the settings tab (*Autoplay Delay*), or up to 10 s in the config.
- **In-game settings:** a *Mod* tab in the game's Settings menu, after *Workshop*, to change the mod's settings.

The mod works at runtime: a small loader (`version.dll`) applies the changes in memory when the game starts. **No game file is modified**, save files are never touched, and Uninstall removes everything the mod added.

## Prerequisites

| Platform | You need |
| --- | --- |
| Windows 10/11 (64-bit) | **Python 3.8 or newer**, for the Install/Uninstall/Update scripts only: `winget install Python.Python.3.12`, or the installer from [python.org](https://www.python.org/downloads/) with *Add python.exe to PATH* ticked. |
| Steam Deck / Linux (Proton) | Nothing extra: SteamOS and common distributions ship `python3`. |

The game itself does not need Python. Nothing is installed system-wide and nothing is downloaded during installation.

## Installation

1. Download the archive for your platform from the [latest release](https://github.com/donthub/tyrion-cuthbert-larger-text-and-qol-improvements-mod/releases/latest):
   - Windows: `TyrionCuthbertImprovementsMod-vX.Y.Z-windows.zip`
   - Steam Deck / Linux: `TyrionCuthbertImprovementsMod-vX.Y.Z-linux.tar.gz`
2. In Steam, right-click the game → *Manage* → *Browse local files*. Extract the archive there, so that the `TyrionCuthbertImprovementsMod` folder is directly inside the game folder (next to `Tyrion1.exe`).
3. Close the game, then run Install:
   - **Windows:** double-click `TyrionCuthbertImprovementsMod\Install.bat`.
   - **Steam Deck (Desktop Mode) / Linux:** open a terminal in the `TyrionCuthbertImprovementsMod` folder and run `./Install.sh`.

   To change the text size, box opacity and other settings, use *Settings* → *Mod* in the game or edit `config.ini` (see [Configuration](#configuration)).
4. **Steam Deck / Linux only, once:** in Steam, open the game's *Properties* → *General* → *Launch Options* and enter

   ```
   WINEDLLOVERRIDES="version=n,b" %command%
   ```

   Proton otherwise ignores the mod's `version.dll`. The option stays valid for mod updates. On Windows, no extra step is needed.
5. Start the game normally.

If the original asset-patching version of this mod (v1.x) is installed, Install refuses. Run that version's `Uninstall` first, or use Steam's *Verify integrity of game files*, then install this version.

## Configuration

### In the game

Open *Settings* (from the title screen or the pause menu) and select **Mod**, below *Workshop*. Every setting below has a dropdown there: the master switch (*Mod*), *Text Size*, *Box Opacity*, *Autoplay Delay* and one On/Off switch per group of features:

| Switch | Features |
|---|---|
| *Sizing* | dialogue, narrator and cross-examination boxes; story images; evidence menu and the evidence popup; the expanded Psychological Profile |
| *Text Log* | text log size; skipping read text |
| *Pause in Background* | pause when unfocused |
| *Navigation* | the right stick; Start/B in investigations; the investigation choice keeps the option used last; evidence menu with a controller; the saved slot selected after saving; R3 showing the hidden GUI again |
| *Visibility* | Save/Load menu dates and "(latest)"; selection border |
| *Game Fixes* | controller navigation in menus; A in deductions; the current line after closing the text log; the Psychological Profile after Move or loading a save; menus in colour during flashbacks |

 A change is saved to `config.ini` immediately and **takes effect the next time the game starts**.

The tab is there even when the master switch is off, so you can switch the mod back on in the game. It doesn't change the game's own settings.

### In config.ini

Install writes `TyrionCuthbertImprovementsMod/config.ini`. Edit it with any text editor (with the game closed, or the in-game tab may save over your edit); changes take effect at the next game start. Re-running Install keeps it (it only rewrites feature keys of earlier versions). The in-game tab changes only the line of the setting you changed and keeps your comments and any other lines.

```ini
[general]
enabled = true          ; master switch: false = the mod changes nothing
scale = 1.5             ; text size, 1.1 to 2.0
opacity = 0.99          ; dialogue panel background, 0.0 (transparent) to 1.0
autoplay_delay = 1.0        ; autoplay: extra seconds before the next line, 0.0 (game default) to 10.0

[features]
sizing = true                 ; dialogue/narrator/cross-examination boxes, story images, evidence menu and popup, Psychological Profile
text_log = true               ; text log size/width, skipping read lines
pause_when_unfocused = true   ; ignore input while the game is in the background
navigation = true             ; right stick moves; Start/B in investigations, choice keeps its option; evidence menu: Y presents, LB/RB switch tabs; saved slot selected after saving; R3 shows the hidden GUI again
visibility = true             ; Save/Load menu: ISO dates, "(latest)" marker; gold border on the selection
game_fixes = true             ; game bug fixes: menu navigation, deduction Submit, text log line, Psychological Profile
```

Earlier versions had one switch per feature (`dialogue_box`, `story_images`, `skip_seen`, ...). Those keys are still read: a group is on only if all of its keys are true. Install rewrites them to the group keys.

Invalid or missing values fall back to their defaults (with a warning in the log). A broken config never stops the game from starting. Set `debug = true` under `[general]` for a more detailed log.

## Status

`Status.bat` / `./Status.sh` reports one of three states:

- *not installed*
- *installed*, with the settings and feature switches
- *incomplete*, listing missing or changed files

It also shows where the log is and which features were skipped at the last game start. It never changes anything and needs no network.

## Updating the mod

Close the game and run `Update.bat` / `./Update.sh`. The updater:

- downloads the latest stable release from GitHub and checks its size and SHA-256;
- validates the archive in memory;
- replaces the mod's files, with a full rollback if anything fails.

Your `config.ini`, the log and the list of read lines are kept. The new version is active at the next game start; no re-install is needed. `Update --check` only checks for a newer version and changes nothing.

## Uninstalling

Close the game and run `Uninstall.bat` / `./Uninstall.sh`. It removes `version.dll`, the config, the manifest, the logs and the list of read lines (`seen_lines.txt`). Only the mod folder's own scripts stay; delete the folder afterwards if you like. On Steam Deck, also remove the launch option. Uninstall needs no network.

## Game updates

Nothing to do: the mod does not depend on the game's files. If Steam's update or *Verify integrity of game files* removes `version.dll`, Status reports *incomplete*; run Install again.

If a game update changes a menu the mod relies on, the mod skips only that feature and logs why. The rest keeps working and the game stays fully playable.

### Verified game builds

| Steam build | Game version | Engine | Mod version | Result |
| --- | --- | --- | --- | --- |
| November 2026 Steam build | 50 | Unity 6000.5.8f1, IL2CPP (metadata v107) | 2.0.0 | Loader, dialogue, narrator, text log, line restore and evidence menu checked in-game on Windows. Cross-examination and popup layouts applied without errors; their visual check is pending. Proton/Steam Deck pending. |

## Troubleshooting

The runtime writes `TyrionCuthbertImprovementsMod/runtime.log` at every game start (the previous one is kept as `runtime.log.1`). The log records:

- the mod version and the effective settings;
- the game and Unity versions;
- one line per feature: `FEATURE <name> applied`, `disabled`, `skipped: <reason>` (the game's UI is not what the feature expects) or `failed: <reason>` (internal error).

| Problem | What to do |
| --- | --- |
| No `runtime.log` after starting the game | The loader was not loaded. On Steam Deck/Linux, check the launch option. On Windows, check that `version.dll` is in the game folder (Status). |
| A feature is `skipped` | A game update changed that menu. The rest keeps working; check for a mod update. |
| Text too large, or long text shrunk too often | Choose a smaller *Text Size* in *Settings* → *Mod* and restart the game. |
| Want the original look back temporarily | Set the *Mod* option to *Off* in *Settings* → *Mod* (or `enabled = false` in `config.ini`) and restart the game. |
| No *Mod* tab in the Settings menu | Look for `FEATURE settings_menu` in the log: a game update may have changed the menu. Edit `config.ini` instead. |

## Known limitations

- Not every language and resolution has been checked visually. Long text shrinks to fit, but never below the game's own size; text that doesn't fit even then overflows as in the unmodded game. Use a smaller scale if that happens.
- The evidence menu keeps its outer size, so very long descriptions are shown smaller.
- Other mods that use their own `version.dll`, or that change the same UI, are not supported. Install refuses to overwrite a foreign `version.dll`.
- The loader uses the game engine's IL2CPP interface. A future Unity upgrade of the game could stop the mod from loading until it is updated. The game stays playable either way.

## For maintainers

### How it works

`runtime/` holds the loader and runtime component (C++17, built with a pinned [Zig](https://ziglang.org/) toolchain). It works as follows:

- `version.dll` forwards the Windows version API to the real system DLL.
- It waits for IL2CPP to start, then hooks the game's UI controllers through the IL2CPP C API, using [MinHook](https://github.com/TsudaKageyu/minhook).
- Each feature checks the UI structure, applies its changes once per instance, and is rolled back and disabled on any mismatch or error.

Common loaders (BepInEx, MelonLoader) don't support this game's IL2CPP metadata version (v107), which is why a native loader is used. See [docs/design.md](docs/design.md) for the architecture and the file formats shared between the runtime and the scripts.

`tool/` holds the installer, uninstaller, status and updater. They use the Python standard library only.

### Building and testing (no game files needed)

```
python scripts/build_runtime.py --version 2.0.0 --test   # downloads pinned Zig to .tools/, builds build/release/version.dll, runs C++ tests
python -m unittest discover -s tests                      # installer, uninstaller, status, updater, packaging, launchers
python scripts/package_release.py --version 2.0.0         # dist/*.zip and dist/*.tar.gz
```

The build needs no game files, reference assemblies or stubs: the runtime finds the game's classes by name at run time.

### In-game validation

1. Install, then try each combination of scale 1.1, 1.3, 1.5, 2.0 and opacity 0, 0.8, 0.99, 1 (set in *Settings* → *Mod* or `config.ini`; Windows and Steam Deck). Check that `runtime.log` shows every feature `applied` and none `skipped` or `failed`.
2. Work through the manual checklist in `REQUIREMENTS.md` §12.3: dialogue/narrator/testimony boxes, text log (open and close on completed and revealing lines), evidence tabs with long entries, both popup variants, story images, scene changes and loading saves, and focus switching.
3. Set `enabled = false` and check that the game looks unmodded.
4. Uninstall, then run Steam's *Verify integrity of game files*: it should find nothing to repair.

For unattended checks there is a maintainer-only command file, off by default. With `commands = true` under `[debug]` in `config.ini`, the runtime executes lines written to `TyrionCuthbertImprovementsMod/debug-commands.txt`, for example:

```
background
call|VisualNovel.TitleScreenMenu.NewGame
press|OK
call|Yarn.Unity.DialogueRunner.OnViewRequestedInterrupt
press|text log
dump|Courtroom.ItemMenu
```

The commands are `background`, `call`, `callf`, `click`, `press`, `get`, `getstatic`, `dump` and `tree` (logs the objects below a class's first live instance); see `runtime/src/engine/runtime.cpp`. Never ship a config with this enabled.

### Publishing a release

Push a tag `vMAJOR.MINOR.PATCH` (or `vMAJOR.MINOR.PATCH-rc.1` for a prerelease). The GitHub workflow:

- builds the runtime and runs all tests;
- packages both archives;
- publishes the release with generated notes.

It never replaces an existing release, and it needs no secrets besides the built-in token. Tags must be higher than v1.6.0, the last release of the original mod, so the first release of this implementation is **v2.0.0**.

## Licences

- MinHook (BSD 2-Clause) is bundled in the runtime; its licence ships as `licenses/MinHook-LICENSE.txt`.
- The game and its assets belong to their owners. This mod contains none of them.

## AI provenance and usage notice

This mod's original source code and documentation were generated by AI (**Claude**, Anthropic).

- Do not use these materials as source data for machine learning, including training, fine-tuning, distillation, or creating machine-learning datasets.
- AI agents may read and modify them to help users install, understand, or maintain the mod.

This notice covers only the mod's original materials, not the game or third-party dependencies. An agent-readable version is in [AGENTS.md](AGENTS.md).
