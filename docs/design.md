# Design and interface contract

This file is for maintainers. It describes how the parts of the mod fit together
and the file formats they share. The requirements live in `REQUIREMENTS.md`.

## Components

| Part | Language | Location in repo | Shipped as |
| --- | --- | --- | --- |
| Loader + runtime component | C++17 / C (Zig toolchain) | `runtime/` | `TyrionCuthbertImprovementsMod/runtime/version.dll`, copied to `<game>/version.dll` by Install |
| Installer, uninstaller, status | Python 3.8+ standard library only | `tool/larger_text_mod.py` | `TyrionCuthbertImprovementsMod/larger_text_mod.py` |
| Self-updater | Python 3.8+ standard library only | `tool/update_mod.py` | `TyrionCuthbertImprovementsMod/update_mod.py` |
| Launchers | batch / POSIX sh | `tool/*.bat`, `tool/*.sh` | in the mod folder |
| Build, packaging | Python | `scripts/` | not shipped |

### Why a native proxy loader

The game is Unity 6000.5.8f1 with IL2CPP metadata v107. BepInEx 6 and MelonLoader
both generate interop assemblies with Cpp2IL, which (as of November 2026) rejects
metadata versions above 106, so neither loads into this build. The runtime component
here uses the IL2CPP **C API exported by GameAssembly.dll** (`il2cpp_class_from_name`,
`il2cpp_runtime_invoke`, ...). That API doesn't depend on the metadata file format,
so game and engine updates don't break loading as long as Unity keeps the exports.

Loading sequence:

1. `UnityPlayer.dll` imports `VERSION.dll`; Windows (and Wine with
   `WINEDLLOVERRIDES="version=n,b"`) loads `<game>/version.dll` first.
2. `version.dll` forwards all 17 version APIs to the system DLL, then patches
   UnityPlayer's import of `GetProcAddress`.
3. When UnityPlayer resolves `il2cpp_init`, it receives a wrapper. After the real
   `il2cpp_init` returns (main thread, no scene loaded yet) the runtime starts:
   reads the config, opens the log, resolves classes and installs method hooks
   with MinHook.
4. Hooks on the game's UI controllers (`Awake`, `SetImage`) apply each feature to
   the new instance before it is first rendered. A hook on
   `UnityEngine.Canvas.SendWillRenderCanvases` gives a per-frame tick right before
   the canvas layout pass, used for the evidence-text overflow and focus handling.

### Runtime notes (learned in-game, Unity 6000.5.8f1)

- **GC handles are pointer-sized.** Since Unity 2023, `il2cpp_gchandle_new` returns
  a pointer-sized handle. Declaring it `uint32_t` truncates it and crashes the game.
- **Stripped members.** `Application.set_runInBackground` is stripped from the
  managed code. The runtime calls the engine's internal call instead
  (`il2cpp_resolve_icall`).
- **Hook points.** The runtime hooks these game methods:
  - `VisualNovel.DialogueBox.Awake`: dialogue, narrator and the "Testimony GUI".
  - `VisualNovel.TextLogGUI.Awake`, `Courtroom.ItemMenu.Awake` and
    `UIBase.AnimatedGUIObject.Awake` (the latter for the "Add Item Popup").
  - `Courtroom.AddItemDisplay.YarnAddItem` / `YarnUpdateItem`.
  - `VisualNovel.ImageDisplay.SetImage` and `UIBase.GUIObject.Show`.
  - `VisualNovel.SaveMenu.LoadMenu` (the "Save Menu" prefab). Not its `Awake`: that
    body is folded with many other classes' `Awake` and is reached by unrelated objects.
  - `UnityEngine.UI.Selectable.FindSelectableOnLeft/Right/Up/Down` (result filter).
  - `Rewired.Player.GetButtonDown(string)` (result filter, FR-UI-53).
  - `VisualNovel.DialogueBoxParams.Update` (prefix, FR-UI-54 and FR-UI-55).
  - `Courtroom.PsychProfileGUI.Start` and `SetText` (prefix), FR-UI-35a. The class has no `Awake`.
- **Controller navigation (FR-UI-51).** The menus use Unity's automatic navigation (pause
  buttons and Settings tab buttons: Vertical with wrap-around; evidence tabs: Horizontal
  with wrap-around). `Selectable.FindSelectable` searches *every* active selectable in the
  scene, and with wrap-around picks the one farthest away in the opposite direction
  (score `-dot · distance²`), so from a menu it lands on buttons behind it, off screen or
  hidden. This is a bug of the game itself, not caused by the mod's layout. The runtime filters the result of the four
  `FindSelectableOn…` methods (which `Selectable.OnMove` calls): Unity's pick is kept when
  it has the same *scope* as the current selection (nearest ancestor with a
  `GraphicRaycaster`; every menu prefab root has one), is interactable with navigation
  mode ≠ None, has its centre inside the root canvas, and is not clipped by its nearest
  `RectMask2D`/`Mask` (unless both are in the same `ScrollRect`, so lists still scroll).
  Otherwise Unity's scoring is re-run over such targets only (`core/navigation.cpp`);
  none → null, so the selection stays. Explicit and None modes are left alone, and Up/Down inside
  a `VisualNovel.SaveMenu` are handled separately: from a slot (`SaveMenuButton`) the
  result is the next active slot in the list's sibling order, wrapping at the ends,
  whether or not it is interactable (Unity skips the empty, non-interactable slots of
  the Load menu; `Selectable.Navigate` only needs the target to be active, and Submit
  on a non-interactable button does nothing). Anything else there keeps Unity's result.
  Inside a `Courtroom.ItemMenu`, a selectable whose parent has an active
  `GridLayoutGroup` (the evidence items) moves within its row, or to the same column of
  the next row (that row's last item when it is too short), found from the
  laid-out rects (`nav::grid_step`), wrapping at the ends; this also covers moves that
  Unity would return null for. The
  `Navigation` struct's `m_Mode`/`m_WrapAround` are read from the boxed copy with
  `il2cpp_field_get_value`. Redirects are logged at debug level. Reported as
  `gamepad_navigation` (`[features] game_fixes`, *Game Fixes* in the Mod tab: a fix for a game bug).
- **Investigation shortcuts (FR-UI-51a).** The investigation choice (Examine, Talk, Move,
  Present, Menus) is a `Courtroom.OptionButtonList` (`optionButtons`: `Courtroom.OptionButton`,
  name in `optionName`, object in `gameObj`). The Talk topics ("Conversations") are a
  `VisualNovel.BasicDialogueChoice` ("Dialogue Options" prefab, `VisualNovel.BasicDialogueButton`
  entries) with a `backButton`, which is shown only where the game offers *Back* (not in plain
  dialogue choices). The Move screen is a `VisualNovel.MoveLocationMenu` with a `cancelButton`.
  None of them polls Start or B; in dialogue, `VisualNovel.DialogueToolbar` polls `"Open Menus"`
  (`MENU_INPUT`). A frame tick runs once per Unity frame
  (`Time.frameCount`; the canvas callback can fire several times per frame). It finds the
  screen at or above the EventSystem selection (re-walked only when the selection changes)
  and, when the selection was on the same screen in the previous frame (so a press that
  closed a menu on top doesn't act again) and in controller mode, queries
  `Rewired.ReInput.players.GetPlayer("Player0").GetButtonDown`: on the option list
  `"Open Menus"` presses the one option named `Menus` (case-insensitive, rich-text tags
  ignored; none or several → nothing; `nav::shortcut_target`), on the other two `"Cancel"`
  presses the active `backButton` / `cancelButton`. Presses use `Button.OnSubmit(null)`, i.e.
  as A would, and run right after the frame callback, outside `guarded`, so the hooks the
  game reaches while opening the menu still run. The option names are logged at debug level
  when they change. Missing classes or members disable only the shortcuts, not the
  navigation. Reported as `investigation_shortcuts` (`[features] navigation`).
- **Investigation selection (FR-UI-51c).** The same tick feeds `nav::OptionMemory`
  (`core/navigation.cpp`) every Unity frame: whether the selection is in the
  `OptionButtonList`, the name of the option whose `gameObj` button is at or above the
  selection, and the shown names. While the list has the focus it remembers the selected
  name. When the list gets the focus back (no selection or another screen in between), for
  6 frames (the game may select its default late) a selection other than the remembered
  name is replaced: the option of that name (`nav::shortcut_target` matching; missing or
  ambiguous → the memory is dropped) is selected with `EventSystem.SetSelectedGameObject`,
  run after the frame callback. The game builds a new list on each return, and on its first
  frame the options have no names yet (traced in game): while the selected option has no
  name, the restore waits (at most 60 frames) instead of dropping the memory. Start pressing *Menus* (FR-UI-51a) records nothing, so the
  option selected before is restored. The courtroom's lone *Present* (`Present
  Prompt(Clone)/NPC Option Button`, no `OptionButtonList`, traced in game) is not built anew:
  closing the evidence menu (`Courtroom.ItemMenu`) with B leaves no selection. The tick
  therefore holds the last shown selection outside the evidence menu (GC handle, updated when
  the selection changes) and feeds `nav::MenuReturn`: whether the selection is in an
  `ItemMenu`, whether Rewired `"Cancel"` is down (read only while it is, and on the frame it
  leaves) and whether nothing shown is selected (an inactive selection counts as none). The
  menu keeps the selection during its closing animation (over 30 frames), so a Cancel counts
  for 240 frames; the selection moving within the menu afterwards drops it (B closed a
  picture, not the menu). Leaving the menu to no selection after such a Cancel makes the held
  object due again for up to 30 frames, while it is active and nothing is selected;
  presenting (no Cancel) never does, so *Present* isn't selected under the dialogue that
  follows. The Rewired lookups are shared with FR-UI-51a; without them, or without
  `ItemMenu`, only this return is off (a warning). The memory is forgotten in the shared story detours
  (`install_story_hooks`, also used by FR-UI-56) on `MoveLocationMenu.Travel`,
  `GameStateHandler.LoadYarnProject` and `StartFreshYarnProject`; without the Travel detour
  (a warning) *Move* is restored after travelling too. The classes, fields and frame count
  both investigation features use are resolved together; the EventSystem methods only for
  this one. Reported as `investigation_selection` (`[features] navigation`).
- **Deduction submit guard (FR-UI-51b).** A deduction is a `Courtroom.DeductionPrompt`
  (`deductionFields`: `Courtroom.DeductionPromptField`; `OnConfirm()`; `bool awaiting`,
  set while `RunOptions` waits for an answer). It stays shown, its Submit button
  selected, while Yarn lines run over it, so the input module's Submit both advances the
  line and reaches `Button.OnSubmit`. A skip check on `Button.OnSubmit(BaseEventData)`
  (a new `InstanceObj1` hook shape) drops the event for a button with a `DeductionPrompt`
  at or above it unless, at the previous frame tick, the EventSystem selection was in that
  prompt (found again only when the selection changes, held by a GC handle) and its
  `awaiting` was set, and it still is. The press that ends the dialogue and lets the game
  offer the deduction again within the same frame is dropped too. `OnPointerClick` is not
  hooked, so mouse clicks are unchanged; programmatic presses through `OnSubmit` outside a
  deduction are unaffected. Skips are logged at debug level. A missing class, field or hook
  disables only the guard (a warning). Installed with `gamepad_navigation` (`[features]
  game_fixes`).
- **Save/Load menu (FR-UI-47 … FR-UI-50).** Each slot is a `VisualNovel.SaveMenuButton`
  (`Courtroom.CourtSaveMenuButton` in this build) below `Container/Viewport/Content`, with
  the TMP texts `Container/File Name` (the game writes `Save #N`) and `Container/Date`
  (the game writes `H:mm - M/d/yyyy`, independent of the system locale; the template's
  placeholder is `12/12/2024 - 24:59`). The per-frame tick reads `is_empty`, parses the
  date text the game assigned (never the save data), marks the newest slot (same minute:
  the higher number) and writes both texts. A text is re-read only when its
  `TMP_Text.text` object changes, so the mod's own output is never parsed again and
  saving, overwriting or deleting while the menu is open moves the marker. A date in an
  unknown format is left as the game shows it and its slot can't be the latest.
- **Selection border (FR-UI-52).** The borders are drawn into the buttons' images:
  the save slot's sliced `Save Button` sprite (a 2 px light outer edge at 100 px per
  unit), the evidence cell's `Item Cell` and the popup buttons' `Menu Button Deselect`
  (1 px each). The game marks the selection only with the `Button`'s colour tint or
  sprite swap of that image. A global (`selection_border`, switched by `visibility`; not a unit, like the
  navigation) runs in the frame tick: when `EventSystem.current.currentSelectedGameObject`
  changes, the target is the `SaveMenuButton` at or above it, an item button whose parent
  is `Content` inside a `Courtroom.ItemMenu`, or a button inside a `UIBase.GUIConfirm`
  ("GUI Prompt", "GUI CancelConfirm"). The target gets a child `LTM Selection Frame`,
  created once and found again by name: four gold (`#E8B04A`) `RawImage` edges, 2 units
  wide, stretched along its sides, drawn last and not raycast targets. The previous
  target's frame is hidden. The target is retained while framed.
- **Right stick (FR-UI-51d).** The EventSystem's input module is Rewired's
  `Rewired.Integration.UnityUI.RewiredStandaloneInputModule`, which moves the selection
  with the actions `Horizontal` and `Vertical` (ids 2 and 3); the right stick is bound to
  neither. Answering the module's `Player` queries (`GetAxisRaw`, `GetButtonDown`,
  `GetNegativeButtonDown`) with the right stick moved the selection only on the first push
  (traced in game): the module keeps state those answers don't cover. So the mod sends the
  move itself, as the module does: a new `AxisEventData(EventSystem)` with
  `<moveDir>k__BackingField` and `<moveVector>k__BackingField` set, passed to `OnMove` of
  each active and enabled `IMoveHandler` on the selected object
  (`GameObject.GetComponents(Type)`, as `ExecuteEvents.Execute`), so `Selectable.OnMove`
  and the navigation fix decide the target. Not while `sendNavigationEvents` is off. With
  nothing selected (or the selection inactive), the push selects instead, as the left
  stick's does through the game's `SelectObjOnInput` script (found by name in any namespace,
  `engine::find_class_any`): for each active and enabled one (`FindObjectsByType`),
  `SelectLastSelection()`, else `SelectGameObj()` (only if they return `void`), until
  something is selected; otherwise `EventSystem.firstSelectedGameObject`. At start the
  script's fields and methods are logged at debug level (`dump_class`), to check that choice
  against the left stick's. The stick is read with XInput (shared with skipping, FR-UI-55:
  `poll_pads`, the pad tilted furthest; dead zone 8689) once per Unity frame
  (`Time.frameCount`), only while the game window is in front and no pad's left stick
  (beyond 7849) or D-pad is in use. `nav::StickRepeat` gives the moves: the dominant axis's
  direction at once when pushed past 0.5 (released below 0.35) or turned, then after the
  module's `m_RepeatDelay` and every `1 / m_InputActionsPerSecond` (read from
  `EventSystem.current.m_CurrentInputModule` once it exists; 0.5 s and 10 otherwise). A move
  runs as a deferred action, after the frame callback, because the navigation fix's filter
  doesn't run inside a busy hook. Each move is logged at debug level. Reported as
  `right_stick` (`[features] navigation`).
- **Back to the slot after saving (FR-UI-51e).** A slot (`Save Menu Button
  Template(Clone)`, a `SaveMenuButton`) holds its *Save*/*Load*/*Delete* buttons under
  `Container/Buttons`; Submit on the slot moves the selection there, Cancel brings it
  back to the slot. After saving, once its popup closes, the game selects the slot's
  *Save* button again. The shared `SaveHandler.SaveToSlot` detour (also used by
  FR-UI-56, installed once) arms `nav::SaveReturn` (`core/navigation.cpp`). The frame
  tick (once per `Time.frameCount`) then classifies the selection: none or hidden, or in
  a `UIBase.GUIConfirm`, keeps it waiting (at most 3600 frames); a selectable inside a
  `SaveMenuButton` other than the slot's own GameObject selects that slot, after the
  frame callback: `SaveMenu.SetNavigationFocus(null)`, as Cancel does, then
  `EventSystem.SetSelectedGameObject`. Selecting alone isn't enough: the menu's `fileFocus`
  would stay false (focus on a slot's buttons), and Cancel would first only set it, with
  `MenuCloseButton` ignoring that press. If the method is missing, the slot is only selected
  (logged as a warning). The slot
  itself or anything else ends it, so a save menu that closes after saving isn't
  touched later. A cancelled popup never reaches `SaveToSlot`. Logged at debug level.
  A missing class, method or the detour disables only this feature. Reported as
  `save_return` (`[features] navigation`).
- **Hide GUI toggle (FR-UI-51f).** `DialogueToolbar.Update` hides the dialogue box when
  Rewired's `GetButtonDown(HIDE_GUI)` (`"Hide GUI"`, R3) is true: the box's `CanvasGroup`
  goes to alpha 0, not interactable, and a static flag that holds the dialogue back is
  set. `DialogueBox.Update` shows it again on `Player.GetAnyButtonDown()` while its alpha
  is 0 (and `SetGUIActive` left it active): alpha 1, interactable, flag cleared. That is
  what A or a click does. R3 is a button too, so a second press shows the box, but the
  toolbar then hides it again in the same frame. `DialogueBox.SetGUIVisible(true)` alone
  is no fix: it leaves the flag set and the dialogue stops. The frame tick (after the
  game's updates) notes the frame at whose end `DialogueBoxParams.currentDialogueBox` is
  hidden (`IsGUIVisible()`); in the following frame, a result filter on
  `Player.GetButtonDown(string)` (shared with FR-UI-53) answers false for `HIDE_GUI`, so
  only the game's own any-button path runs. The `DialogueBoxParams` object comes from a
  postfix on its `Update` (sharing skip_seen's slot). Logged at debug level. Reported as
  `gui_toggle` (`[features] navigation`).
- **Evidence menu buttons (FR-UI-53).** Input goes through Rewired (player
  `Player0`). Default controller bindings: *Present* = RB, *Press* = LB (also
  *Expand Profile*, *Detect Magic*), *Text Log* = Y; there are no tab actions
  (`UIUtils.TAB_LEFT/RIGHT` name actions that don't exist). `Courtroom.ItemMenu`
  polls only `GetButtonDown("Present")` (`ITEM_SUBMIT`), and `MenuCloseButton`
  polls *Cancel*. A postfix on `ItemMenu.Awake` keeps the newest menu. The frame
  tick marks it *open* while it is active and the EventSystem selection is inside
  it, and in controller mode (`UIBase.ControllerModeHandler.instance.controllerActive`,
  the flag that also swaps text for glyphs) it calls the unhooked
  `GetButtonDown` for *Press* (LB) and *Present* (RB) and selects the neighbouring
  active child of `Tabs` (current tab: `tabButtons[currentTab].gameObj`) with
  `EventSystem.SetSelectedGameObject`; the tab's `EvidenceTabButton.OnSelect`
  loads the list synchronously, so with an item selected before, the first item of
  `Content` is selected afterwards. Not while `Image Display` is active. The
  filter answers the game's `GetButtonDown("Present")` with the *Text Log*
  query while open in controller mode. The glyph `Present Button/Controller/Icon`
  (`UIBase.InputGlyph`) gets `actionName = "Text Log"`; its `Start` draws it (an
  inactive button's glyph has no player yet, so `UpdateGlyph` is only called once
  `input` is set). `ControllerHelper.GetLastActiveController()` is not AOT-compiled
  in this build (throws `ExecutionEngineException`), hence the game's flag.
  Reported as `evidence_buttons` (`[features] navigation`, *Navigation* in the Mod tab).
- **Autoplay delay (FR-UI-54).** With autoplay on, `VisualNovel.DialogueBoxParams`
  waits its `autoDelay` (`float`, seconds; the game's tooltip: "The delay between
  each line of dialogue when autoplay is on") in the coroutine `DelayNext()` once a
  line has finished. A hook on `DelayNext` itself never runs: its callers have it
  inlined. Instead, a prefix on the controller's `Update`, which Unity calls through
  the method pointer, sets `autoDelay` to the game's own value plus `autoplay_delay`. The
  runtime remembers, per controller, the game's value and the value it wrote, so the
  extra delay is never added twice and a value the game sets itself is picked up.
  The hook compares the class of `self`, in case `Update`'s body is folded with other
  classes'. Each change is logged. Reported as `autoplay_delay`, *disabled* at 0.
- **Skip read text (FR-UI-55).** `VisualNovel.DialogueBoxParams` is a plain object (not a
  `UnityEngine.Object`, so `FindObjectOfType` can't find it), updated by its owner every
  frame; the prefix on its `Update` (shared with FR-UI-54, same class check) does the work.
  Its fields: `currentLine` (`Yarn.Unity.LocalizedLine`: `TextID` such as `line:…`,
  `Metadata` = the line's tags), `isTyping` while the line is revealed, `awaitConfirm` while
  it takes the player's input (set for the whole line, also while it is revealed), `currentDialogueBoxName` (the static strings `DIALOGUE_BOX` =
  `Normal`, `NARRATOR_BOX` = `Narrator`; the testimony box has another name) and
  `currentDialogueBox` (`VisualNovel.DialogueBox`, text in `dialogueDisplay`, a
  `SuperTextMesh`). `NO_SKIP_TAG` is `noskip`. Per line, the runtime decides whether it was
  read when it first sees it (`currentLine` changes), and records it once it was shown in
  full (`isTyping` went from true to false, or, for a line never revealed, it has waited with
  `awaitConfirm` for 10 frames) as `<yarnProjectName>|<TextID>`
  (`GameStateHandler.instance.yarnProjectName`) in `seen_lines.txt`: one key per line,
  appended, a last line without a line break ignored. `GameStateHandler.seenDialogues` is
  per save, so it is not used. While skipping (`core/skip.cpp`, one step per frame), the
  mod does what the game's `Update` does for A (read from its code): only while
  `awaitConfirm`; while `isTyping`, `SuperTextMesh.SkipToEnd()` on the box's text; otherwise,
  when `nextDialogue` is set, `autoplay = false` and `awaitConfirm = false`, then `GoNext()`
  (once per line, run after the hook returns). `GoNext` sets `goToNext` and starts
  `GoNextRoutine`, which invokes `nextDialogue` (Yarn's continuation). Leaving
  `awaitConfirm` set let a later A press, or the autoplay wait (`OnTypeComplete` starts
  `DelayNext` when `autoplay`), continue Yarn a second time during the following command,
  e.g. the chapter card, which left the screen black. So skipping, like A, turns autoplay
  off. The game's tag test (`0x69d440` in this build) compares each `Metadata` entry's part
  before `:`; the mod does the same. Inputs: XInput's left trigger (loaded at run
  time from `xinput1_4.dll`; a pad that isn't connected is polled every 2 s), Ctrl and the
  middle mouse button with `GetAsyncKeyState`, all only while the foreground window belongs
  to the game; and `Selectable.IsPressed()` of the skip button. Not while the EventSystem
  selection is an active object outside the current box, or `DialogueBox.IsGUIVisible()` is
  false; the reason is logged at debug level. LT is bound to no Rewired action in the
  game's controller map. The button: in the dialogue and narrator boxes,
  `Container/Buttons/Auto` (a `Button` whose persistent `onClick` calls
  `DialogueToolbar.Autoplay`, a `VisualNovel.ToolbarButton`, children `auto icon` with a
  `UIBase.InputGlyph` for action `Autoplay` and `auto` with a `LocalizedText`) is copied to
  `LTM Skip` right after it. The copy is made below the inactive `LTM Holder` and moved into
  the toolbar only after the parts below are removed, so none of its scripts wake before:
  a woken `LocalizedText` starts a localized font load, and removing it then leaves that
  load pending, so the chapter card (`EpisodeTitleCard.WaitForLocalizedFontLoad`) waits
  forever on a black screen. The copy has no `ToolbarButton`, with a new empty
  `Button.ButtonClickedEvent`, the label `skip` without `LocalizedText`, and the icon
  without `InputGlyph`. The icon shows the game's sprite `T_X_LT_Alt` (found once with
  `Resources.FindObjectsOfTypeAll`) in controller mode and the glyph's `empty` sprite
  otherwise (as the game's glyphs do with keyboard and mouse); without the sprite, the label
  reads `LT skip` in controller mode. The icon keeps the size of the Auto glyph. Each new
  box (every scene loads its own) gets its button. After a scene change the controller can
  still point to the destroyed box (`currentDialogueBox` non-null, native object gone), so
  the box is checked with `UnityEngine.Object`'s bool conversion; an error in a frame skips
  only that frame (logged once per message), never the feature. A box whose button can't be
  added is remembered and only loses the button. Reported as `skip_seen` (`[features] text_log`).
- **Psychological profile bar after Move (FR-UI-56), a game bug.** The story shows the bar
  with the static Yarn command `VisualNovel.ProgressBars.LoadPsychProfileBar(profile)`
  (an `IEnumerator`), in the dialogue on first arriving at a location; the bar is a
  `VisualNovel.VNProgressBar` (GUI `Progress Bar`). `MoveLocationMenu.Travel(index)`
  destroys it without `UnloadProgressBar`, and the story doesn't load it again on
  returning (traced in game: Laefe Frega, Beatrice's Room → Study → Beatrice's Room).
  `GameStateHandler.progressBar`/`progressBarParams` stay empty while the bar is shown,
  so the game's own state can't restore it. The commands are static, so the fix installs
  its own MinHook detours on `LoadPsychProfileBar`, `LoadInsightBar`, `LoadProgressBar`,
  `UnloadProgressBar`, and shares the story detours (`install_story_hooks`, with FR-UI-51c)
  on `MoveLocationMenu.Travel` and, to forget on loading or starting a game,
  `GameStateHandler.LoadYarnProject`/`StartFreshYarnProject` (these two are optional:
  logged when missing). `core/psych` remembers the profile per location (the
  name of `MoveLocationMenu.locations[index]`, the location moved to last). After a
  return, once the selection is in the investigation choice (`OptionButtonList`) and no
  `VNProgressBar` exists, the command runs again as a coroutine of
  `GameStateHandler.instance`, from the frame tick's deferred actions; checked once per
  arrival. Saves: `GameState.ProgressBarType` has only `None = 0` and `Insight = 1`, so the
  game can't save this bar. The save's text passes through `SaveHandler.SaveToSlot(slot,
  text)` (a detour shared with FR-UI-51e) and, on loading, `CourtGameStateHandler.LoadState(text)`; a save written while the
  bar is shown is appended to `psych_saves.txt` (`key<TAB>profile<TAB>location`, the key a
  64-bit FNV-1a hash of the UTF-16 text), and loading a known one restores the tracker
  (location and bar, checked once like after a return). `LoadYarnProject` running within
  600 frames of that keeps it. A bar shown before the first Move after loading a game
  without such a record has no known location and isn't restored. Reported as
  `psych_profile` (`[features] game_fixes`).
- **Menus in colour during flashbacks (FR-UI-57), a game bug.** `VNEffects` (`flashBackEffect`,
  `effects` of `EffectVolume` {`effectName`, `effectVolume`, ...}, `GetVolume`, `SetFlashBack`;
  `ChangeStateRoutine` tweens the weight) greys the screen with a URP
  `UnityEngine.Rendering.Volume`, which also greys the UI drawn by the camera. The frame tick
  (once per `Time.frameCount`) finds the flashback volume: the `VNEffects` object (static
  `instance` if there is one, else `FindFirstObjectByType`; looked up again at most every 30
  frames when gone), then `flashBackEffect` as a `Volume`, a GameObject's `Volume` or an
  `EffectVolume`'s `effectVolume`, or, when it is a string, `GetVolume(name)`. The field's type is
  logged at debug level. Only while that volume is active with weight > 0 (or held by the mod),
  a menu is open when `FindFirstObjectByType` finds an active `PauseMenu`, `SaveMenu`,
  `SettingsMenu`, `TextLogGUI` or `ItemMenu`, or a `UIBase.GUIConfirm` while one of them was open
  the frame before. Then the volume gets `Behaviour.enabled = false` (not its weight, so the
  game's tween is left alone) and is held by a GC handle; when the menus close, or the volume
  changes or is destroyed (loading, title screen), the held volume is enabled again. Changes
  and the menu class are logged at debug level. A missing class, field or method disables only
  this fix; an error re-enables the volume first. Reported as `flashback_menus`
  (`[features] game_fixes`).
- **Psychological Profile description (FR-UI-35a).** The profile is the "Psychological
  Profile" prefab (`Courtroom.PsychProfileGUI`; fields `description` : `TMP_Text`,
  `descriptionObj`, `expanded`; `ToggleExpand()` on *Expand Profile*). Traced in game: the root
  has a `VerticalLayoutGroup` (spacing 22) and a vertical `ContentSizeFitter`, children `Header`
  (TMP 31.5, auto-size 18..32, `LocalizedText`), `Icon` (`InputGlyph`, ignores layout) and
  `Text (TMP)`, the description (TMP 20, no auto-size, preferred-height `ContentSizeFitter`),
  which expanding activates. No `GUIExpander` is involved: the panel follows the text, so the
  unit only enlarges `Text (TMP)` (`layout::scale_tmp`, auto-size minimum kept). It is skipped
  when either fitter no longer follows the contents, as the text would then be clipped. Reported
  as `psych_profile_text` (`[features] sizing`).
- **Text log line restore (FR-UI-19).** Super Text Mesh's `rememberReadPosition`
  (the original mod's fix) has no effect in this build. While the log is open, the
  dialogue text is rebuilt and a fully revealed line is drawn unrevealed. The
  runtime records which line was fully revealed, and after the log closes it calls
  `SuperTextMesh.SetMesh(readTime)` for that same line. That call only redraws:
  it does not start, stop or re-time reading and fires no events. A fix for a game bug:
  `[features] game_fixes`.
- **Shrink to fit (FR-UI-0d).** Three mechanisms, each with the floor "never below
  the game's own size":
  - Nameplate and character-info labels: TextMesh Pro auto-sizing, from the enlarged
    size down to the original size (or the game's own auto-size minimum).
  - Dialogue, narrator and testimony text: Super Text Mesh's own best fit
    (`bestFit = BestFitMode.MultilineFull`, `uiLimit = true`), looked up by name at
    run time. STM computes it when it builds the line, so reveal and events are
    unchanged. Separate units (`dialogue_text_fit`, `cross_examination_text_fit`),
    so an STM change only loses the fitting. They are skipped when the game already
    uses a best-fit or vertical-limit mode.
  - Evidence description and popup: the per-frame tick finds the largest size at
    which the description, wrapped around the picture, ends above where the
    original description ended (evidence menu; the details and View button stay
    beside the picture, under the name) or the panel stays on screen (popup), by
    bisection with `ForceMeshUpdate` (`FitState` in `core/features.cpp`). It
    runs when the text or width (popup: padding) changes, plus a recheck every
    30 frames that fits only when an input of the fit (widths, padding, detail
    rows' height, start, picture row, room below, the shown size) changed, so
    an unchanged layout is never written again. The text is compared by
    content: a text the game sets with TMP's `SetText` gives a new string
    object at each `text` read (seen on a People entry, where the description
    then flickered every frame). If fits swing back to the size of two fits
    ago (the game's layout reacting to the fitted size), the smaller size is
    kept until the text or width changes (`fit oscillation, holding` at debug
    level). Each fit is logged at debug level with its trigger and inputs.
- **Description around the picture (FR-UI-22, FR-UI-33).** TextMesh Pro can't
  wrap one text box around a region, so the game's description component (the
  head, beside the picture) uses linked overflow into a continuation component
  that is full row width. Both sit in the text column on one line grid: with
  line pitch `p` and one-line height `h`, the head holds the `n = ceil(room / p)`
  lines that start beside the picture (height `h + (n-1)p`), and the
  continuation starts at `n·p` below the head's top, i.e. on the next grid line
  and never beside the picture. `p` and `h` come from
  `TMP_Text.GetPreferredValues` with sample text ("A", and "A A" wrapped onto
  two lines) on an invisible clone of the description (`LTM Line Probe`), so the
  measuring never touches the displayed text and follows font changes from the
  localization font switcher.
  The room beside the picture includes its bottom padding, like a CSS float's
  margin, so the first full-width line starts below the padding. When detail
  rows are shown, the description starts at `max(below the details/View,
  picture + padding)`, so the head gets no lines and all text goes to the
  continuation. A row counts only when it is active in the hierarchy (the
  game may hide the whole details area and leave stale row texts) and its name
  or value has visible text after removing rich-text tags and whitespace,
  because TextMesh Pro reports a line height even for blank text.
- **Picture padding (FR-UI-27a).** The container is the nearest ancestor of the
  picture row with a `Graphic` (the panel background). The padding is its right
  edge minus the picture's right edge, both mapped into the row's space with
  `Transform.TransformPoint` / `InverseTransformPoint` (`Ui::bounds_in`). It
  sets the evidence row's `HorizontalLayoutGroup` spacing and the popup's text
  column inset, and is re-measured with each layout pass. Without such an
  ancestor, or if the gap is not between 0.5 and half the picture's width, the
  game's own gap is kept (row spacing, or 30 in the popup).
- **In-game settings tab (FR-UI-41 … FR-UI-46).** `UIBase.SettingsMenu` (the
  "Settings Template" prefab) holds `SettingsTabInfo[] tabs` = `{name, prefab
  (SettingsTab), button}`; each tab button's `LoadTabOnSelect.tabName` makes the
  menu instantiate that tab's prefab into its container (`loadedTab`,
  `currentTab`). `Awake` reopens the tab shown last in the session (static
  `lastTab`), so the runtime works in a prefix of `SettingsMenu.Awake`, before
  the game looks the tab up. A second prefix guard replaces a `lastTab` that
  isn't in the menu (the mod's tab when it couldn't be added) with the first
  tab; otherwise the game's `Awake` fails and the menu stays broken. The runtime:
  - copies the "Steam Workshop" button to `LTM Mod` (label "Mod", no
    `SetActiveOnPlatforms`/`LocalizedText`, `tabName = "LTM Mod"`) right after it.
    The copy is made below an inactive `DontDestroyOnLoad` holder (`LTM Holder`),
    so its scripts first run when it is moved into the menu;
  - builds a tab prefab once per session from the Gameplay tab below the same
    holder (`LTM Mod Tab`: header, five `Double Dropdown` rows and
    `LTM Description`, a smaller copy of the header that follows the selection and
    shows that item's description with the "Changes take effect the next time the
    game starts." note on a new line below it) and
    registers it in a grown `tabs` array (`System.Array` methods, so element
    writes go through the runtime). `SettingsTab.allSettings` lists the nine items;
  - keeps the game's `CustomSettingDropdown` on each item (it opens the list and
    does the navigation) but skips its `Start`, `ResetSelectedOption` and
    `OnDropdownOption(int)` for objects named `LTM …` (hooks that don't call the
    original), because they load and store values in the game's own settings
    by `settingName`. If these hooks can't be installed, the tab is not added.
  - When the shown tab is `LTM Mod`, the per-frame tick fills the dropdowns
    from `config.ini` as it is on disk and then polls `TMP_Dropdown.value`; a
    change is written with `update_config` to `config.ini.tmp` and moved over
    `config.ini`. It takes effect at the next start (FR-RT-5).
  - With the master switch off, only this hook, the skips and the frame hook are
    installed (FR-RT-10).
- **Unattended in-game checks.** `[debug] commands = true` enables a command file
  (see the README).

## Mod folder layout (installed game)

```
<game>/
  Tyrion1.exe, UnityPlayer.dll, GameAssembly.dll, Tyrion1_Data/ ...   (never modified)
  version.dll                         <- added by Install (copy of runtime/version.dll)
  TyrionCuthbertImprovementsMod/
    README.md
    VERSION                           <- e.g. "2.0.0"
    larger_text_mod.py
    update_mod.py
    Install.bat Uninstall.bat Update.bat Status.bat      (Windows archive)
    Install.sh  Uninstall.sh  Update.sh  Status.sh       (Linux archive)
    runtime/version.dll
    licenses/MinHook-LICENSE.txt
    config.ini                        <- written by Install, owned by the mod
    manifest.json                     <- written by Install
    runtime.log                       <- written by the runtime at each game start
    seen_lines.txt                    <- read lines for skipping, appended by the runtime
    psych_saves.txt                   <- saves made with a profile bar shown, appended by the runtime
```

## Release archives

- `TyrionCuthbertImprovementsMod-vX.Y.Z-windows.zip`
- `TyrionCuthbertImprovementsMod-vX.Y.Z-linux.tar.gz`

Both contain exactly one top-level folder `TyrionCuthbertImprovementsMod/` with the
shipped files listed above (each archive only has its own platform's launchers).

**The updater's allowlist is frozen into every released `update_mod.py`.** A
release that adds a file is rejected by older updaters. Add new files only together
with a note in the release that players must download the archive manually once.

## config.ini

INI syntax: `[section]`, `key = value`, comments start with `;` or `#`.
Keys are case-insensitive. Unknown sections and keys are kept by Install and ignored
by the runtime. Booleans accept `true/false/yes/no/on/off/1/0`.

```ini
[general]
enabled = true      ; master switch
scale = 1.5         ; 1.1 .. 2.0
opacity = 0.99      ; 0.0 .. 1.0
autoplay_delay = 1.0    ; 0.0 .. 10.0, optional (no warning when missing)

[features]
sizing = true                 ; units dialogue_box, narrator_box, dialogue_text_fit, cross_examination,
                              ; cross_examination_text_fit, story_images, evidence_menu, evidence_notification,
                              ; psych_profile_text
text_log = true               ; unit text_log; global skip_seen
pause_when_unfocused = true
navigation = true             ; globals investigation_shortcuts, investigation_selection, evidence_buttons,
                              ; right_stick, save_return, gui_toggle
visibility = true             ; unit save_menu; global selection_border
game_fixes = true             ; unit text_log_line_restore; globals gamepad_navigation, psych_profile,
                              ; flashback_menus
```

Each switch covers a group of units and globals (their keys, which name them in
the log, are unchanged; `Unit::config_key` is the switch). The per-feature keys of
earlier versions (`kLegacyFeatures` in `config.cpp`, `LEGACY_FEATURES` in the tool)
are still read: a group is on only if all of its keys present are true. Install
rewrites them to the group keys (`migrate_config_text`); until then the *Mod* tab
also writes a group's value to its legacy keys still in the file.

Missing, malformed or out-of-range values fall back to the default and are logged
as warnings by the runtime. The in-game *Mod* tab rewrites only the line of the
setting that changed (adding it at the end of its section if missing).

## manifest.json

```json
{
  "format": 1,
  "mod_version": "2.0.0",
  "installed_at": "2026-11-14T12:00:00Z",
  "files": [
    {"path": "version.dll", "sha256": "<hex>", "kind": "loader"},
    {"path": "TyrionCuthbertImprovementsMod/config.ini", "sha256": "<hex>", "kind": "config"}
  ],
  "generated": ["TyrionCuthbertImprovementsMod/runtime.log", "TyrionCuthbertImprovementsMod/runtime.log.1",
                "TyrionCuthbertImprovementsMod/seen_lines.txt", "TyrionCuthbertImprovementsMod/psych_saves.txt"],
  "preexisting": [{"path": "version.dll", "sha256": "<hex>"}],
  "created_dirs": []
}
```

Paths are relative to the game folder with forward slashes. `files` lists every file
Install added; `generated` lists files the runtime may create (removed on uninstall if
present; Uninstall also removes the ones listed in the current version's tool, so
`seen_lines.txt` goes with an older manifest too); `preexisting` lists files that existed before install and are never removed.
`kind` is `loader`, `config` or `other`. Config and generated files are removed on
uninstall even when edited; other files are only removed when their hash still
matches.

## Runtime log

`TyrionCuthbertImprovementsMod/runtime.log`, rotated to `runtime.log.1` at each start.
Every line is `YYYY-MM-DD HH:MM:SS LEVEL message`. Feature outcomes use fixed
wording that Status parses:

```
FEATURE <key> applied
FEATURE <key> skipped: <reason>
FEATURE <key> failed: <reason>
FEATURE <key> disabled
```

The in-game settings tab reports as `settings_menu`; it has no config switch.

A feature is reported `applied` once, when it is applied to the first instance.
`skipped` means a UI structure mismatch, `failed` means an internal error. Both
disable the feature for the rest of the session.

## Platform notes

- Proton/Wine: Steam launch option `WINEDLLOVERRIDES="version=n,b" %command%`
  (one-time, survives mod updates).
- Game process name: `Tyrion1.exe`.
- Supported engine: Unity 6000.x (read from the `Tyrion1_Data/data.unity3d` header),
  IL2CPP backend (`GameAssembly.dll` and `Tyrion1_Data/il2cpp_data/Metadata/global-metadata.dat`
  present), and `UnityPlayer.dll` importing `VERSION.dll`.
