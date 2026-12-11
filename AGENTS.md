# Studio Duo agent guide

Studio Duo is a C++20 JUCE desktop DAW for macOS and Windows (AGPL-3.0-only).
`docs/` is the source of truth; this file only orients agents and links the
repository skills.

## Layout

| Path | Contents |
| --- | --- |
| `src/model/` | `Project` model, typed `ProjectCommand`s, undo stack, transport/arrangement editing |
| `src/audio/` | `StudioAudioEngine`, device manager, real-time playback/recording |
| `src/ui/` | JUCE components; `MainComponent` owns the workspace and transport |
| `src/workflow/` | Workspace command IDs, default shortcuts, macros |
| `src/project_io/`, `src/dawproject_io/`, `src/studio_one_io/` | Native package, migrations, interchange |
| `src/plugin_host/`, `src/devices/` | VST3/AU/CLAP/ARA hosting, sandbox bridge, bundled processors |
| `src/render/`, `src/mastering/` | Offline render, audio/GIF export, mastering |
| `tests/` | One `StudioDuoTests` executable with named suites, plus Python tool tests |
| `docs/` | User guide, design, development, formats, release docs |
| `website/` | Vite static site with Playwright tests |

## Build and test

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DSTUDIO_DUO_BUILD_TESTS=ON
cmake --build build --config Release --parallel
ctest --test-dir build --build-config Release --parallel 4 --output-on-failure --no-tests=error
```

The first configure fetches and patches pinned dependencies and takes a while;
run long builds in the background. See
[studio-duo-build-test](.claude/skills/studio-duo-build-test/SKILL.md).

## Rules

- Audio callback code is real-time: no allocation, locks, file access, logging,
  parsing, or blocking IPC ([design](docs/design.md#real-time-rules)).
- User-visible project edits go through typed `ProjectCommand`s so undo, redo,
  autosave, and tests keep working.
- Every new `.cpp`/`.h` must be listed in **both** source lists in
  `CMakeLists.txt` (app target and `StudioDuoTests`) when tests use it.
- Tests use only synthetic data and generated or redistributable audio.
- Update `docs/` (usually `docs/user-guide.md`) when behavior, shortcuts,
  formats, or setup change. Keep `README.md` to orientation only.
- Persisted format changes need a schema version bump and migration
  ([project format](docs/project-format.md#migrations)).
- CI runs macOS (arm64 and Intel) and Windows with `fail-fast`; a cancelled
  sibling job is not passing coverage.

## Repository skills

Load the skill that matches the task from `.claude/skills/`:

| Skill | Use for |
| --- | --- |
| [studio-duo-build-test](.claude/skills/studio-duo-build-test/SKILL.md) | Configure, build, run or add tests, CI failures |
| [studio-duo-ui](.claude/skills/studio-duo-ui/SKILL.md) | JUCE UI, transport controls, shortcuts, keyboard focus, popups |
| [studio-duo-project-model](.claude/skills/studio-duo-project-model/SKILL.md) | Model fields, commands, persistence, schema versions, migrations |
| [studio-duo-audio-engine](.claude/skills/studio-duo-audio-engine/SKILL.md) | Engine, real-time safety, recording, metronome, offline render |
