---
name: studio-duo-audio-engine
description: Work on Studio Duo's real-time audio engine - StudioAudioEngine playback, pause/stop, recording, metronome click, monitoring, engine snapshots, plugin sandbox timing, and offline render parity. Use when touching src/audio, src/render, or anything that runs on the audio callback.
---

# Studio Duo audio engine

Read [design.md real-time rules](../../../docs/design.md#real-time-rules) and the
architecture section of [development.md](../../../docs/development.md#architecture)
before changing callback code.

## Real-time contract

On the audio callback: no heap allocation, mutexes, file access, logging,
XML/JSON, string building, or blocking IPC. Communicate with atomics,
preallocated bounded queues, and immutable snapshots swapped at safe
boundaries. Sandboxed plugin bridges have hard deadlines and must never stall
the callback.

## Structure

- `src/audio/StudioAudioEngine.{h,cpp}`: transport (`play`, `pause` keeps the
  playhead, `stop` rewinds to zero), recording (`isRecording`), MIDI capture,
  metronome, meters, and `updateProject(project, pluginRuntimeRequests)`,
  which rebuilds the engine snapshot from the model on the message thread.
- Metronome level, accent level, subdivision, and output channel come from the
  project (and per-section click overrides via `Project::clickSettingsAt`) into
  the snapshot; the callback only reads snapshot values.
- `src/mix/`: routing graph, compiler, solo resolution.
- `src/render/`: offline render uses the same graph and scheduling as playback.
  Live-only features (metronome, live inputs) are excluded from exports.
- UI never drives the callback directly: it changes the project through
  commands, then the engine picks up a new snapshot.

## Recording lifecycle (UI side)

`MainComponent::toggleRecording` starts takes on armed tracks;
`stopTransportAndRecording` / `finishRecording` stop capture and finalize WAVs
off the audio thread (`recordingFinalizationInProgress` blocks new transport
actions until done). Stopping must not change track arm state.

## Verify

- Engine and routing tests: `tests/TransportTests.cpp`,
  `tests/SectionTransportTests.cpp`, `tests/RoutingEngineTests.cpp`,
  `tests/RenderEngineTests.cpp`, `tests/PluginRackEngineTests.cpp`.
- Keep multiple engines on the heap in tests.
- Manual checks for recording and MIDI are listed in `docs/development.md`
  ("Manual multitrack recording test", "Manual MIDI/editor test").
