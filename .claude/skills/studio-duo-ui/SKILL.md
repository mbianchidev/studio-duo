---
name: studio-duo-ui
description: Change Studio Duo's JUCE user interface - MainComponent, transport bar (play, stop, record, loop, metronome), workspace shortcuts and the Space key, keyboard focus, icon buttons, popup menus and CallOutBox panels, settings components. Use when adding or fixing UI controls, shortcuts, or transport behavior.
---

# Studio Duo UI

## Where things live

- `src/ui/MainComponent.{h,cpp}`: workspace, transport strip, menus, and most
  UI actions. It is very large; locate code with `grep -n`, then read ranges.
- `src/ui/MainComponentCommands.cpp`: `ApplicationCommandTarget` glue,
  `workspaceCommandEnabled`, `executeWorkspaceCommand`, `handleWorkspaceKey`.
- `src/workflow/WorkspaceCommands.{h,cpp}`: `WorkspaceCommand` IDs, names,
  categories, default keys, and `workspaceShortcutAllowed` focus rules.
- `src/ui/StudioIconButton.*`: icon buttons (`StudioIcon`), accessible label,
  tooltip, `onSecondaryClick` for right-click.
- `src/ui/StudioTheme.h`: `StudioColours` palette. Use it, not literal colours.
- `src/ui/TransportSettingsComponent.*`: section tempo, meter, and click editors.

## Transport and keyboard rules

- Space maps to `WorkspaceCommand::playPause` and calls
  `MainComponent::togglePlayback()`: play, pause, or stop an active recording.
  It must never start recording or change track arm state. Recording starts
  only from Record (`toggleRecording`).
- A control clicked with the mouse must not capture Space. Buttons and other
  focusable controls either use `setMouseClickGrabsKeyboardFocus(false)` or
  check `PointerPressTracker::pressedWithin` (`src/ui/PointerPressTracker.h`)
  before handling Space. Keyboard-reached controls (Tab) still activate with
  Space or Return.
- New shortcuts go in `workspaceCommands()` with a default key; check
  `workspaceShortcutAllowed` so text fields and the MIDI editor keep their keys.

## Changing project state from UI

Never mutate `project` directly. Use the typed command helpers so changes are
undoable and reach the engine:

- transport, metronome, punch, loop, count-in: `changeTransportState(lambda)`
  (`ProjectTransportState`); add any new field to its equality check there.
- selected track: `changeSelectedTrackState`; otherwise `perform(std::make_unique<...Command>())`.

Sliders that write project state should use
`setChangeNotificationOnlyOnRelease(true)` so a drag creates one undo step.

## Popups

- Menus: `juce::PopupMenu` with lambdas capturing `this` and, when async, a
  `juce::Component::SafePointer`.
- Floating panels: build a small `juce::Component`, then
  `juce::CallOutBox::launchAsynchronously(std::move(panel), anchor.getScreenBounds(), nullptr)`.
  See `MetronomeVolumeComponent` and `showMetronomeVolume()`.

## Accessibility

Every control needs a title or accessible label and a tooltip. Give testable
children a `setComponentID`. Keep keyboard reachability (Tab, Return, Space,
Shift+F10 context menus).

## Finish

- Add new UI files to both source lists in `CMakeLists.txt`.
- Add a headless component test (see studio-duo-build-test).
- Update `docs/user-guide.md` for any visible behavior or shortcut change,
  including the shortcut table under "Essential controls".
