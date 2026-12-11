---
name: studio-duo-project-model
description: Change Studio Duo's project model and persistence - Project fields, typed ProjectCommands and undo, ProjectTransportState, native .studioduo package format, JSON schema versions, migrations, and DAWproject or Studio One interchange mapping. Use when adding or changing saved project data or undoable edits.
---

# Studio Duo project model

Reference docs: [project-format.md](../../../docs/project-format.md),
[dawproject.md](../../../docs/dawproject.md), [studio-one.md](../../../docs/studio-one.md).

## Model and commands

- `src/model/ProjectModel.{h,cpp}`: `Project`, tracks, clips, transport fields,
  `validate`, and JSON read/write (`toVar` / property readers with defaults).
- `src/model/ProjectCommands.{h,cpp}`: `ProjectCommand` (`name`, `perform`,
  `undo`), `CommandStack`, and concrete commands.
- Transport and metronome settings round-trip through `ProjectTransportState`
  (`fromProject` and the apply path in `SetProjectTransportCommand`). A new
  transport field must be added there and to the equality check in
  `MainComponent::changeTransportState`.
- Editing helpers live in `ArrangementEditing`, `TransportEditing`,
  `LinkedEditModel`, `PluginRack`.

Every user-visible edit is a command: `perform` validates and returns an error
string instead of partially applying; `undo` restores the exact prior state.

## Adding a persisted field

1. Add the field with a safe default in `ProjectModel.h`.
2. Write and read it in `ProjectModel.cpp`; reading must tolerate its absence.
3. Extend `validate` with range checks.
4. If older files need a value other than the default, or the meaning of data
   changes, bump `Project::currentFormatVersion`, add a step in
   `src/project_io/ProjectMigration.cpp`, add
   `docs/schema/project-vN.schema.json`, and update the Migrations list in
   `docs/project-format.md`. Older schema files stay as history.
5. Decide interchange behavior: map it in `src/dawproject_io/DawProjectIO.cpp`
   or report it as unsupported (see `unsupported.metronome` there), and check
   `src/studio_one_io/` import.
6. Exclude it from offline/isolated renders where it is a live-only setting
   (`src/render/ArrangementRender.cpp` disables the metronome, for example).

## Tests

- Round-trip save/load and validation: `tests/ModelTests.cpp`,
  `tests/ProjectHardeningTests.cpp`.
- Migrations: `tests/ProjectMigrationTests.cpp` (source immutability, defaults,
  stable IDs).
- Interchange: `tests/DawProjectTests.cpp`, `tests/StudioOneProjectTests.cpp`,
  `tests/ProjectExchangeTests.cpp`.
- Command undo/redo: exercise `perform`, `undo`, `redo` on a synthetic project.
