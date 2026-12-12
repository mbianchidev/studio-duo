# Contributing to Studio Duo

Studio Duo welcomes focused contributions that move the accepted design toward
a reliable cross-platform DAW.

## Before coding

1. Read the [product and technical design](design.md).
2. Keep the real-time rules non-negotiable: no allocation, locks, file access,
   logging, parsing, or blocking IPC on the audio callback.
3. Open an issue before large architectural changes or new dependencies.

Coding agents start from [`AGENTS.md`](../AGENTS.md) (also loaded through
`CLAUDE.md`), which links task-specific skills in `.agents/skills/` (`.claude/skills` is a symlink to it) for builds
and tests, UI, the project model, and the audio engine. Keep them in sync when
workflows or conventions change.

## Development workflow

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DSTUDIO_DUO_BUILD_TESTS=ON
cmake --build build --config Release --parallel
ctest --test-dir build --build-config Release --output-on-failure
```

Keep changes narrow, use typed project commands for user-visible edits, and add
tests for model, persistence, or engine behavior. Audio fixtures must be
generated or redistributable and must not contain customer or personal data.

## Dependency updates

Repository settings enable Dependabot alerts and automated security-fix pull
requests. `.github/dependabot.yml` schedules grouped weekly GitHub Actions
version updates once the configuration reaches the default branch. Review
these updates through the normal macOS/Windows CI and human review workflow;
updates are not automatically merged.

Dependabot does not manage the native `FetchContent` pins in `CMakeLists.txt`.
Review those dependencies manually, including compatibility, versioned source
patches, licenses, and redistributed rebuilding materials when changing a pin.
[Upstreaming dependency patches](upstream-patches.md) tracks which local
patches are still needed and holds the versions prepared for each upstream.
Alerts only cover dependencies that GitHub can recognize in its dependency
graph; enabling alerts does not imply complete native C++ dependency coverage.

## Pull requests

- Explain the user-facing behavior and architectural impact.
- Include macOS and Windows implications.
- State how real-time safety was preserved.
- Update documentation when setup, behavior, formats, or architecture change.
- Keep commits free of generated build output.

By contributing, you agree that your contribution is licensed under
AGPL-3.0-only.
