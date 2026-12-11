---
name: studio-duo-build-test
description: Configure, build, and test Studio Duo (C++20 JUCE DAW) with CMake and CTest; run focused test suites, add a new test suite or test file, and handle macOS/Windows CI failures. Use for any build, compile, link, test, or CI task in this repository.
---

# Studio Duo build and test

Details live in [docs/development.md](../../../docs/development.md); this is the
working checklist.

## Build

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DSTUDIO_DUO_BUILD_TESTS=ON
cmake --build build --config Release --parallel
```

- The first configure fetches JUCE, CLAP, ARA, LAME, libsamplerate, and
  Signalsmith, and applies checked patches (needs Git). A cold build compiles
  about 800 units: run it in the background and check the log afterwards.
- `build*/` is gitignored. Reuse an existing `build/` and rebuild incrementally.
- A generator or compiler change needs a fresh build directory.
- Codec-only work can use `-DSTUDIO_DUO_AUDIO_EXPORT_TESTS_ONLY=ON` in a
  separate `build-audio-export/` directory.

After a build, look for new warnings in the files you changed, not only for
errors; CI surfaces them too.

## Test

```sh
ctest --test-dir build --build-config Release --parallel 4 --output-on-failure --no-tests=error
```

Focused suites while iterating:

```sh
./build/StudioDuoTests_artefacts/Release/StudioDuoTests --suite=uiIconTests --suite=transportTests
```

Unknown suite names fail. Labels: `hardening`, `startup`, `suite`,
`qualification`, `release`, `updates` (`ctest -L hardening`).

## Add tests

1. Put assertions in an existing `tests/*Tests.cpp` file that matches the area,
   using `expect(condition, "behavior sentence")` from `tests/TestHarness.h`.
2. For a new suite: declare `void fooTests();` in `tests/TestSuites.h`, add
   `RUN_SUITE(fooTests);` in `tests/ModelTests.cpp`, and list the new `.cpp` in
   the `StudioDuoTests` sources in `CMakeLists.txt`. CMake discovers suites from
   the `RUN_SUITE` lines and registers `StudioDuoTests.fooTests` in CTest.
3. Any production `src/` file the tests use must also be listed in the
   `StudioDuoTests` source list (it duplicates the app list rather than linking
   a library).
4. Use synthetic projects (`studio::Project::createDefault()`), generated audio,
   and temporary directories. Never commit customer or personal data.
5. Keep multi-engine fixtures on the heap; Windows' 1 MiB stack is too small
   for several `StudioAudioEngine` instances.
6. UI components can be tested headless: construct them, find children by
   `setComponentID`, and drive them with `setValue(..., sendNotificationSync)`
   or synthetic `juce::MouseEvent`s from `Desktop::getMainMouseSource()`.

## CI

`.github/workflows/ci.yml` builds `macos-latest`, `macos-26-intel`, and
`windows-latest` with `fail-fast: true`, then a cross-platform exchange job.
A cancelled job means a sibling failed or a newer push superseded the run; it
is not a pass. Read the failing job log (`gh run view <id> --log-failed`), fix
the cause, push, and watch the new run to completion.
