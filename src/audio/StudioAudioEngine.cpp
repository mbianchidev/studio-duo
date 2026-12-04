#include "StudioAudioEngine.h"
#include "AudioMemoryBudget.h"
#include "model/TransportEditing.h"
#include "model/PluginRack.h"

#include "logging/StudioLogger.h"
#include "mix/RoutingGraph.h"
#include "mix/RoutingGraphCompiler.h"
#include "midi/MidiEditing.h"
#include "plugin_host/PluginFormats.h"
#include "plugin_host/ClapPluginInstance.h"
#include "plugin_host/PluginAudioBuses.h"
#include "devices/DeviceRegistry.h"
#include "platform/MediaFileRevision.h"

#include <signalsmith-stretch/signalsmith-stretch.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <span>
#include <set>
#include <thread>

namespace studio
{
namespace
{
thread_local bool offlineRenderCallback = false;
bool midiReleaseMessage(const juce::MidiMessage& message) noexcept
{
    return message.isNoteOff() || message.isAllNotesOff() || message.isAllSoundOff()
        || (message.isController() && message.getControllerNumber() == 64 && message.getControllerValue() < 64);
}
juce::String preparedClipKey(const AudioClip& clip, double rate, const MediaFileRevision& revision)
{
    const auto path = clip.sourceFile.getFullPathName();
    auto key = juce::String(path.length()) + ":" + path + ":" + revision.key;
    const auto append = [&key](double value)
    {
        key << ":" << juce::String::toHexString(std::bit_cast<juce::int64>(value));
    };
    append(rate);
    append(clip.durationSeconds);
    append(clip.sourceOffsetSeconds);
    append(clip.sourceLengthSeconds);
    append(clip.sourceRangeStartSeconds);
    append(clip.sourceRangeEndSeconds);
    append(clip.playbackRate);
    key << ":" << static_cast<int>(clip.stretchMode) << ":" << (clip.reversed ? 1 : 0);
    for (const auto& marker : clip.warpMarkers)
    {
        append(marker.timelineOffsetSeconds);
        append(marker.sourceSeconds);
    }
    return key;
}

juce::AudioFormatWriterOptions writerOptions(double sampleRate, int channels)
{
    return juce::AudioFormatWriterOptions {}
        .withSampleRate(sampleRate)
        .withNumChannels(channels)
        .withBitsPerSample(24);
}

std::int64_t wrapLoopPosition(std::int64_t position,
                              std::int64_t loopStart,
                              std::int64_t loopEnd) noexcept
{
    const auto loopLength = loopEnd - loopStart;
    if (loopLength <= 0 || position < loopEnd)
        return position;
    return loopStart + (position - loopStart) % loopLength;
}

std::vector<PluginInsert> runtimeRackInserts(
    const std::vector<StudioAudioEngine::PluginRuntimeRequest>& requests,
    const juce::String& trackId, int processingQuantum)
{
    std::vector<PluginInsert> inserts;
    for (const auto& request : requests)
    {
        if (request.trackId != trackId)
            continue;
        PluginInsert insert;
        insert.id = request.insertId;
        insert.name = request.name;
        insert.kind = request.kind;
        insert.containerId = request.containerId;
        insert.bypassed = request.bypassed;
        insert.missing = request.missing;
        insert.gainDecibels = request.gainDecibels;
        if (!insert.isContainer() && !request.bypassed && !request.missing
            && (request.description.has_value() || request.deviceIdentifier.isNotEmpty()))
        {
            insert.latencySamples = std::max(0, request.latencySamples)
                + (request.bridgeMode == PluginBridgeMode::sandboxed ? processingQuantum : 0);
            insert.tailSeconds = std::max(0.0, request.tailSeconds);
        }
        inserts.push_back(std::move(insert));
    }
    return inserts;
}

std::uint64_t pluginStateHash(const juce::MemoryBlock& state)
{
    auto hash = std::uint64_t { 1469598103934665603ULL };
    const auto* bytes = static_cast<const std::uint8_t*>(state.getData());
    for (std::size_t index = 0; index < state.getSize(); ++index)
    {
        hash ^= bytes[index];
        hash *= 1099511628211ULL;
    }
    return hash;
}

juce::Result validateRecordingPlan(const RecordingPlan& plan)
{
    if (!std::isfinite(plan.transportStartSeconds)
        || !std::isfinite(plan.captureStartSeconds)
        || !std::isfinite(plan.captureEndSeconds)
        || !std::isfinite(plan.transportEndSeconds)
        || !std::isfinite(plan.loopStartSeconds)
        || !std::isfinite(plan.loopEndSeconds)
        || plan.transportStartSeconds < 0.0
        || plan.captureStartSeconds < plan.transportStartSeconds
        || (plan.captureEndSeconds >= 0.0
            && plan.captureEndSeconds <= plan.captureStartSeconds)
        || (plan.transportEndSeconds >= 0.0
            && plan.transportEndSeconds < plan.captureStartSeconds)
        || (plan.captureEndSeconds >= 0.0
            && plan.transportEndSeconds >= 0.0
            && plan.transportEndSeconds < plan.captureEndSeconds)
        || (plan.loopEnabled
            && (plan.loopStartSeconds < 0.0
                || plan.loopEndSeconds <= plan.loopStartSeconds)))
    {
        return juce::Result::fail("The recording transport range is invalid.");
    }
    return juce::Result::ok();
}

std::shared_ptr<juce::AudioProcessor> messageThreadOwnedProcessor(
    std::unique_ptr<juce::AudioProcessor> processor)
{
    if (processor == nullptr)
        return {};
    auto playHead = std::make_shared<PluginHostPlayHead>();
    processor->setPlayHead(playHead.get());
    return {
        processor.release(),
        [playHead](juce::AudioProcessor* value)
        {
            if (value == nullptr)
                return;
            auto destroy = [value, playHead]() mutable
            {
                delete value;
                playHead.reset();
            };
            const auto* messages =
                juce::MessageManager::getInstanceWithoutCreating();
            if (messages == nullptr
                || messages->isThisTheMessageThread())
            {
                destroy();
                return;
            }
            if (!juce::MessageManager::callAsync(
                    std::move(destroy)))
            {
                value->setPlayHead(nullptr);
                logError(
                    "plugin.runtime",
                    "Message thread unavailable during processor teardown.");
            }
        }
    };
}

struct RecordingCallbackScope
{
    ~RecordingCallbackScope()
    {
        if (counter != nullptr)
            counter->fetch_sub(1, std::memory_order_acq_rel);
    }

    std::atomic<int>* counter = nullptr;
};

struct AtomicCounterScope
{
    ~AtomicCounterScope()
    {
        counter.fetch_sub(1, std::memory_order_acq_rel);
    }

    std::atomic<int>& counter;
};

float automatedVolumeGain(
    const std::optional<CompiledAutomationLane>& automation,
    std::int64_t sample,
    float fallback) noexcept
{
    if (!automation.has_value())
        return fallback;
    const auto normalized = juce::jlimit(
        0.0,
        1.0,
        automation->valueAt(sample));
    return juce::Decibels::decibelsToGain(
        static_cast<float>(-60.0 + normalized * 72.0));
}

float automatedPan(
    const std::optional<CompiledAutomationLane>& automation,
    std::int64_t sample,
    float fallback) noexcept
{
    return automation.has_value()
        ? static_cast<float>(
              juce::jlimit(0.0, 1.0, automation->valueAt(sample))
                  * 2.0
              - 1.0)
        : fallback;
}

void prepareSingleChannelPan(float& left,
                             float& right,
                             float pan) noexcept
{
    if (std::abs(pan) < 0.0001f)
        return;

    constexpr auto silence = 1.0e-9f;
    if (std::abs(right) <= silence
        && std::abs(left) > silence)
        right = left;
    else if (std::abs(left) <= silence
             && std::abs(right) > silence)
        left = right;
}

bool automatedSwitch(
    const std::optional<CompiledAutomationLane>& automation,
    std::int64_t sample,
    bool fallback) noexcept
{
    return automation.has_value()
        ? automation->valueAt(sample) >= 0.5
        : fallback;
}
}

bool StudioAudioEngine::waitForPluginRuntimeTransition(
    int timeoutMilliseconds)
{
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(
            std::max(1, timeoutMilliseconds));
#if JUCE_MODAL_LOOPS_PERMITTED
    if (auto* messages =
            juce::MessageManager::getInstanceWithoutCreating();
        messages != nullptr && messages->isThisTheMessageThread())
    {
        while (pluginRuntimeTransitionPending()
               && !shuttingDown.load(std::memory_order_acquire)
               && std::chrono::steady_clock::now() < deadline)
        {
            messages->runDispatchLoopUntil(5);
        }
        return !shuttingDown.load(std::memory_order_acquire)
            && !pluginRuntimeTransitionPending();
    }
#endif
    while (pluginRuntimeTransitionPending()
           && !shuttingDown.load(std::memory_order_acquire)
           && std::chrono::steady_clock::now() < deadline)
    {
        juce::Thread::sleep(1);
    }
    return !shuttingDown.load(std::memory_order_acquire)
        && !pluginRuntimeTransitionPending();
}

StudioAudioEngine::LockFreeRecorder::LockFreeRecorder()
    : juce::Thread("Studio Duo recorder")
{
}

StudioAudioEngine::LockFreeRecorder::~LockFreeRecorder()
{
    stop();
}

juce::Result StudioAudioEngine::LockFreeRecorder::start(const juce::File& destination,
                                                        double newSampleRate,
                                                        int channels,
                                                        int firstInputChannel)
{
    if (isActive())
        return juce::Result::fail("A recording is already in progress.");

    destination.getParentDirectory().createDirectory();
    if (destination.existsAsFile() && !destination.deleteFile())
        return juce::Result::fail("Could not replace the existing recording.");

    std::unique_ptr<juce::OutputStream> stream = destination.createOutputStream();
    if (stream == nullptr)
        return juce::Result::fail("Could not open the recording file for writing.");

    juce::WavAudioFormat wav;
    writer = wav.createWriterFor(stream, writerOptions(newSampleRate, juce::jlimit(1, 2, channels)));
    if (writer == nullptr)
        return juce::Result::fail("Could not create the WAV recording writer.");

    if (ringBuffer == nullptr)
        ringBuffer = std::make_unique<juce::AudioBuffer<float>>(2, capacitySamples);
    if (recordingWaveform == nullptr)
        recordingWaveform = std::make_unique<RecordingWaveform>();

    outputFile = destination;
    recordingSampleRate = newSampleRate;
    recordingChannels = juce::jlimit(1, 2, channels);
    recordingFirstInputChannel = juce::jmax(0, firstInputChannel);
    fifo.reset();
    ringBuffer->clear();
    samplesWritten.store(0, std::memory_order_relaxed);
    samplesDropped.store(0, std::memory_order_relaxed);
    samplesCaptured.store(0, std::memory_order_relaxed);
    recordingWaveform->reset();
    accepting.store(true, std::memory_order_release);
    startThread();
    return juce::Result::ok();
}

StudioAudioEngine::RecordingResult StudioAudioEngine::LockFreeRecorder::stop()
{
    stopAccepting();
    return finishStop();
}

void StudioAudioEngine::LockFreeRecorder::stopAccepting() noexcept
{
    accepting.store(false, std::memory_order_release);
    signalThreadShouldExit();
}

StudioAudioEngine::RecordingResult StudioAudioEngine::LockFreeRecorder::finishStop()
{
    RecordingResult result;
    result.file = outputFile;

    if (!isThreadRunning() && writer == nullptr)
        return result;

    signalThreadShouldExit();
    if (!stopThread(5000))
    {
        result.result = juce::Result::fail("The recording writer did not stop cleanly.");
        return result;
    }

    if (writer != nullptr)
        writer->flush();
    writer.reset();

    result.durationSeconds = static_cast<double>(samplesWritten.load(std::memory_order_acquire))
        / recordingSampleRate;

    const auto dropped = samplesDropped.load(std::memory_order_acquire);
    if (dropped > 0)
        result.warning = "Dropped "
            + juce::String(dropped)
            + " samples because disk writing fell behind.";

    return result;
}

void StudioAudioEngine::LockFreeRecorder::push(const float* const* inputs,
                                               int inputChannels,
                                               int sourceSampleOffset,
                                               int samples) noexcept
{
    if (!accepting.load(std::memory_order_acquire) || samples <= 0)
        return;

    const auto writable = std::min(samples, fifo.getFreeSpace());
    if (writable < samples)
        samplesDropped.fetch_add(samples - writable, std::memory_order_relaxed);

    int start1 = 0;
    int size1 = 0;
    int start2 = 0;
    int size2 = 0;
    fifo.prepareToWrite(writable, start1, size1, start2, size2);

    const auto copyRegion = [&](int destinationStart, int count, int sourceStart)
    {
        for (int channel = 0; channel < recordingChannels; ++channel)
        {
            const auto sourceChannel = recordingFirstInputChannel + channel;
            const auto* source = sourceChannel < inputChannels ? inputs[sourceChannel] : nullptr;
            if (source != nullptr)
                ringBuffer->copyFrom(channel,
                                     destinationStart,
                                     source + sourceSampleOffset + sourceStart,
                                     count);
            else
                ringBuffer->clear(channel, destinationStart, count);
        }
    };

    copyRegion(start1, size1, 0);
    copyRegion(start2, size2, size1);
    fifo.finishedWrite(size1 + size2);
    samplesCaptured.fetch_add(size1 + size2, std::memory_order_relaxed);
    recordingWaveform->push(inputs,
                            inputChannels,
                            recordingFirstInputChannel,
                            recordingChannels,
                            writable,
                            sourceSampleOffset);
}

void StudioAudioEngine::LockFreeRecorder::noteDroppedSamples(int samples) noexcept
{
    if (samples > 0)
        samplesDropped.fetch_add(samples, std::memory_order_relaxed);
}

bool StudioAudioEngine::LockFreeRecorder::isActive() const noexcept
{
    return accepting.load(std::memory_order_acquire);
}

int StudioAudioEngine::LockFreeRecorder::availableSamples() const noexcept
{
    return fifo.getFreeSpace();
}

double StudioAudioEngine::LockFreeRecorder::capturedDurationSeconds() const noexcept
{
    return static_cast<double>(samplesCaptured.load(std::memory_order_relaxed))
        / recordingSampleRate;
}

std::vector<float> StudioAudioEngine::LockFreeRecorder::waveform() const
{
    return recordingWaveform != nullptr
        ? recordingWaveform->snapshot()
        : std::vector<float> {};
}

void StudioAudioEngine::LockFreeRecorder::run()
{
    while (!threadShouldExit() || fifo.getNumReady() > 0)
    {
        int start1 = 0;
        int size1 = 0;
        int start2 = 0;
        int size2 = 0;
        fifo.prepareToRead(8192, start1, size1, start2, size2);

        if (size1 + size2 == 0)
        {
            wait(2);
            continue;
        }

        bool writeSucceeded = true;
        if (writer != nullptr && size1 > 0)
            writeSucceeded = writer->writeFromAudioSampleBuffer(*ringBuffer, start1, size1);
        if (writer != nullptr && size2 > 0)
            writeSucceeded = writer->writeFromAudioSampleBuffer(*ringBuffer, start2, size2)
                && writeSucceeded;

        if (!writeSucceeded)
            samplesDropped.fetch_add(size1 + size2, std::memory_order_relaxed);
        else
            samplesWritten.fetch_add(size1 + size2, std::memory_order_relaxed);

        fifo.finishedRead(size1 + size2);
    }
}

StudioAudioEngine::StudioAudioEngine(
    juce::File pluginBridgeWorker)
    : pluginBridgeWorkerExecutable(
          std::move(pluginBridgeWorker)),
      queuedSoftwareMidi(std::make_unique<SoftwareMidiEvent[]>(softwareMidiCapacity)),
      incomingSoftwareMidi(std::make_unique<SoftwareMidiEvent[]>(softwareMidiCapacity))
{
    formatManager.registerBasicFormats();
    midiCollector.reset(sampleRate.load(std::memory_order_relaxed));
    midiCollector.ensureStorageAllocated(65536);
    incomingMidi.ensureSize(65536);
#if defined(STUDIO_DUO_TESTING)
    testingMidiInput.ensureSize(65536);
#endif
    physicalInputToCallbackChannel.fill(-1);
    physicalOutputToCallbackChannel.fill(-1);
    for (auto& snapshot : snapshots)
    {
        snapshot.sampleRate = sampleRate.load();
        snapshot.lengthSamples = static_cast<std::int64_t>(snapshot.sampleRate * 8.0);
        snapshot.loopEndSample = snapshot.lengthSamples;
    }
}

StudioAudioEngine::InsertRuntime::InsertRuntime()
    : parameterEvents(
          static_cast<std::size_t>(
              PluginBridgeSharedState::maxParameterEvents))
{
    automationBoundaries.reserve(
        static_cast<std::size_t>(
            PluginBridgeSharedState::maxParameterEvents * 2)
        + static_cast<std::size_t>(
            PluginBridgeSharedState::maxBlockSize / 8 + 2));
    midi.ensureSize(65536);
    midiInput.ensureSize(65536);
    midiSegment.ensureSize(65536);
}

StudioAudioEngine::InsertRuntime::~InsertRuntime()
{
    if (inProcess != nullptr)
        inProcess->releaseResources();
}

StudioAudioEngine::~StudioAudioEngine()
{
    editorCallbacksAlive->store(false, std::memory_order_release);
    shutdown();
}

juce::Result StudioAudioEngine::initialise(juce::AudioDeviceManager& manager)
{
    shutdown();
    shuttingDown.store(false, std::memory_order_release);

    if (manager.getCurrentAudioDevice() == nullptr)
        return juce::Result::fail("No audio device is open.");

    deviceManager = &manager;
    deviceManager->addMidiInputDeviceCallback({}, &midiCollector);
    deviceManager->addAudioCallback(this);
    return juce::Result::ok();
}

void StudioAudioEngine::shutdown()
{
    shuttingDown.store(true, std::memory_order_release);
    playing.store(false, std::memory_order_release);
    monitoringEnabled.store(false, std::memory_order_release);
    midiInputEnabled.store(false, std::memory_order_release);
    softwareMidiAuditionEnabled.store(false, std::memory_order_release);
    softwareMidiGeneration.fetch_add(1, std::memory_order_acq_rel);
    midiRecordingActive.store(false, std::memory_order_release);
    midiRecordingGeneration.fetch_add(
        1,
        std::memory_order_acq_rel);
    recordingAccepting.store(false, std::memory_order_release);
    calibrationActive.store(false, std::memory_order_release);
    calibrationResultReady.store(false, std::memory_order_release);
    closeInProcessEditors();

    if (deviceManager != nullptr)
    {
        deviceManager->removeAudioCallback(this);
        deviceManager->removeMidiInputDeviceCallback(
            {},
            &midiCollector);
        deviceManager = nullptr;
    }

    waitForRecordingCallbacks();
    waitForMidiRecordingCallbacks();
    recordingFinalizer.removeAllJobs(false, -1);
    if (activeRecorderCount.load(std::memory_order_acquire) > 0)
        finishRecordingSession();
    recordingFinalizing.store(false, std::memory_order_release);
#if JUCE_MODAL_LOOPS_PERMITTED
    if (auto* messages =
            juce::MessageManager::getInstanceWithoutCreating();
        messages != nullptr && messages->isThisTheMessageThread())
    {
        while (!pluginRuntimeBuilder.removeAllJobs(false, 0))
            messages->runDispatchLoopUntil(5);
    }
    else
#endif
    {
        pluginRuntimeBuilder.removeAllJobs(false, -1);
    }

    struct RuntimeCleanupState
    {
        std::mutex mutex;
        std::condition_variable condition;
        bool completed = false;
    };
    const auto cleanupState =
        std::make_shared<RuntimeCleanupState>();
    pluginRuntimeBuilder.addJob(
        [this, cleanupState]
        {
            {
                const juce::ScopedLock lock(pluginRequestLock);
                for (auto& graph : pluginRuntimeGraphs)
                {
                    for (auto& track : graph.tracks)
                    {
                        for (auto& insert : track.inserts)
                        {
                            if (insert.inProcess != nullptr)
                                insert.inProcess->releaseResources();
                            insert.araDocument.reset();
                        }
                    }
                }
            }
            {
                const std::lock_guard lock(cleanupState->mutex);
                cleanupState->completed = true;
            }
            cleanupState->condition.notify_one();
        });
#if JUCE_MODAL_LOOPS_PERMITTED
    if (auto* messages =
            juce::MessageManager::getInstanceWithoutCreating();
        messages != nullptr && messages->isThisTheMessageThread())
    {
        for (;;)
        {
            {
                const std::lock_guard cleanupGuard(
                    cleanupState->mutex);
                if (cleanupState->completed)
                    break;
            }
            messages->runDispatchLoopUntil(5);
        }
    }
    else
#endif
    {
        std::unique_lock cleanupLock(cleanupState->mutex);
        cleanupState->condition.wait(
            cleanupLock,
            [cleanupState] { return cleanupState->completed; });
    }
    {
        const juce::ScopedLock lock(pluginRequestLock);
        for (auto& graph : pluginRuntimeGraphs)
            graph.tracks.clear();
    }
    activePluginRuntime.store(0, std::memory_order_release);
    readingPluginRuntime.store(-1, std::memory_order_release);
    activeSnapshot.store(0, std::memory_order_release);
    activeRenderPair.store(0, std::memory_order_release);
    readingSnapshot.store(-1, std::memory_order_release);
    for (auto& generation : snapshotGenerations)
        generation.store(0, std::memory_order_relaxed);
    for (auto& readers : snapshotReaders)
        readers.store(0, std::memory_order_relaxed);
    for (auto& generation : pluginRuntimeGenerations)
        generation.store(0, std::memory_order_relaxed);
    for (auto& readers : pluginRuntimeReaders)
        readers.store(0, std::memory_order_relaxed);
    pluginLateBlocks.store(0, std::memory_order_relaxed);
    pluginAutomationEventsDropped.store(
        0,
        std::memory_order_relaxed);
    exclusiveAudioOperation.store(0, std::memory_order_release);
    {
        const juce::ScopedLock lock(pluginRequestLock);
        pendingPluginRequests.clear();
        activePluginRequests.clear();
        activePluginStateOrigins.clear();
        pendingPluginSnapshot.reset();
        pendingPluginFingerprint.clear();
        buildingPluginFingerprint.clear();
        desiredPluginFingerprint.clear();
        activePluginFingerprint.clear();
        pendingPluginGeneration = 0;
        pendingSnapshotGeneration = 0;
        desiredPluginGeneration = 0;
        activePluginGeneration = 0;
        hasPendingPluginRequest = false;
        pluginBuilderRunning = false;
        pluginStateCapturePending = false;
        pendingEditorCloseRequired = false;
        activeSnapshotTemplate.reset();
        activeSnapshotRevision = 0;
        pluginSnapshotRefreshRevision = 0;
        pluginSnapshotRefreshPending = false;
        pluginSnapshotRefreshRunning = false;
    }
    {
        const juce::ScopedLock lock(pluginStatusLock);
        pluginStatuses.clear();
    }
}

juce::Result StudioAudioEngine::updateProject(
    const Project& project,
    std::vector<PluginRuntimeRequest> pluginRequests)
{
    return updateProjectInternal(
        project,
        std::move(pluginRequests),
        false);
}

juce::Result StudioAudioEngine::validateProjectPreparation(
    const Project& project, std::vector<PluginRuntimeRequest> requests)
{
    prepareRackRequests(project, requests);
    juce::String error;
    return buildSnapshot(project, currentSampleRate(), requests, error)
        ? juce::Result::ok() : juce::Result::fail(error);
}

juce::Result StudioAudioEngine::updateProjectInternal(
    const Project& project,
    std::vector<PluginRuntimeRequest> pluginRequests,
    bool renderOwned)
{
    if (renderInProgress.load(std::memory_order_acquire)
        && !renderOwned)
        return juce::Result::fail(
            "Wait for the active render to finish.");
    juce::String error;
    prepareRackRequests(project, pluginRequests);
    auto snapshot = buildSnapshot(project,
                                  currentSampleRate(),
                                  pluginRequests,
                                  error);
    if (!snapshot.has_value())
        return juce::Result::fail(error);
    metronomeEnabled.store(project.metronomeEnabled, std::memory_order_release);
    monitoringEnabled.store(
        std::any_of(
            project.tracks.cbegin(),
            project.tracks.cend(),
            [&project](const auto& track)
            {
                return track.type == TrackType::audio
                    && (track.inputMonitoring || track.armed)
                    && project.isTrackActive(track.id);
            }),
        std::memory_order_release);
    midiInputEnabled.store(
        std::any_of(
            project.tracks.cbegin(),
            project.tracks.cend(),
            [&project](const auto& track)
            {
                return track.armed && project.isTrackActive(track.id)
                    && (track.type == TrackType::instrument
                        || track.type == TrackType::midi);
            }),
        std::memory_order_release);

    requestPluginRuntime(
        std::move(pluginRequests),
        std::move(*snapshot),
        renderOwned);
    return juce::Result::ok();
}

void StudioAudioEngine::play() noexcept
{
    if (renderInProgress.load(std::memory_order_acquire))
        return;
    playing.store(true, std::memory_order_release);
}

void StudioAudioEngine::pause() noexcept
{
    if (renderInProgress.load(std::memory_order_acquire))
        return;
    playing.store(false, std::memory_order_release);
    softwareMidiGeneration.fetch_add(1, std::memory_order_acq_rel);
    requestMidiNoteTermination();
}

void StudioAudioEngine::stop() noexcept
{
    if (renderInProgress.load(std::memory_order_acquire))
        return;
    playing.store(false, std::memory_order_release);
    playheadSample.store(0, std::memory_order_release);
    softwareMidiGeneration.fetch_add(1, std::memory_order_acq_rel);
    requestMidiNoteTermination();
}

void StudioAudioEngine::seekSeconds(double seconds) noexcept
{
    if (renderInProgress.load(std::memory_order_acquire))
        return;
    auto target = static_cast<std::int64_t>(
        std::max(0.0, seconds) * currentSampleRate());
    {
        const juce::ScopedLock lock(pluginRequestLock);
        if (activeSnapshotTemplate != nullptr
            && activeSnapshotTemplate->loopEnabled)
        {
            target = wrapLoopPosition(
                target,
                activeSnapshotTemplate->loopStartSample,
                activeSnapshotTemplate->loopEndSample);
        }
    }
    playheadSample.store(target, std::memory_order_release);
    softwareMidiGeneration.fetch_add(1, std::memory_order_acq_rel);
    requestMidiNoteTermination();
}

void StudioAudioEngine::setControlSurfaceInputReservation(juce::String identifier)
{
    midiCollector.setReservedInput(std::move(identifier));
}

void StudioAudioEngine::setMidiAuditionEnabled(bool enabled) noexcept
{
    softwareMidiAuditionEnabled.store(enabled, std::memory_order_release);
}

juce::Result StudioAudioEngine::enqueueMidiInput(
    const juce::String& trackId,
    const juce::MidiMessage& message)
{
    if (renderInProgress.load(std::memory_order_acquire))
        return juce::Result::fail("Wait for the active render before playing drum pads.");
    const auto size = message.getRawDataSize();
    const auto key = midiInputTrackKey(trackId);
    if (trackId.isEmpty() || key == 0 || size < 1 || size > 3
        || message.getChannel() < 1 || message.getChannel() > 16)
        return juce::Result::fail("Drum input requires a MIDI track and a short channel message.");

    // UI producers serialize here; the audio consumer only touches the fixed FIFO.
    const juce::ScopedLock lock(pluginRequestLock);
    if (activeSnapshotTemplate == nullptr)
        return juce::Result::fail("The drum track is unavailable or its MIDI routing is not ready.");
    const auto target = std::find_if(activeSnapshotTemplate->midiTracks.begin(), activeSnapshotTemplate->midiTracks.end(),
        [key](const auto& track) { return track.runtimeKey == key; });
    if (target == activeSnapshotTemplate->midiTracks.end())
        return juce::Result::fail("The drum track is unavailable or its MIDI routing is not ready.");
    if (!target->active && !midiReleaseMessage(message))
        return juce::Result::fail("Activate or unfreeze the track before playing MIDI input.");

    int start = 0, count = 0, secondStart = 0, secondCount = 0;
    softwareMidiFifo.prepareToWrite(1, start, count, secondStart, secondCount);
    if (count + secondCount == 0)
    {
        softwareMidiGeneration.fetch_add(1, std::memory_order_acq_rel);
        requestMidiNoteTermination();
        return juce::Result::fail("Drum input overflowed. Pending hits were discarded and notes released.");
    }
    auto& event = queuedSoftwareMidi[static_cast<std::size_t>(
        count > 0 ? start : secondStart)];
    event.targetTrackKey = key;
    event.generation = softwareMidiGeneration.load(std::memory_order_acquire);
    event.timestampSeconds = juce::Time::getMillisecondCounterHiRes() * 0.001;
    event.size = size;
    std::copy_n(message.getRawData(), size, event.data.begin());
    softwareMidiFifo.finishedWrite(1);
    return juce::Result::ok();
}

bool StudioAudioEngine::resetPluginProcessing()
{
    if (recordingAccepting.load(std::memory_order_acquire)
        || activeRecorderCount.load(std::memory_order_acquire) > 0
        || recordingFinalizing.load(std::memory_order_acquire)
        || pluginStateOperationActive.load(std::memory_order_acquire))
    {
        return false;
    }

    auto expectedReset = false;
    if (!pluginResetInProgress.compare_exchange_strong(
            expectedReset,
            true,
            std::memory_order_acq_rel))
    {
        return false;
    }
    struct ResetScope
    {
        ~ResetScope()
        {
            active.store(false, std::memory_order_release);
        }

        std::atomic<bool>& active;
    } resetScope { pluginResetInProgress };
    if (!waitForPluginProcessingToStop(2000))
        return false;

    const auto resetDelay = [](auto& delay)
    {
        if (delay.state == nullptr)
            return;
        delay.state->buffer.clear();
        delay.state->writePosition = 0;
        delay.state->samplesWritten.store(
            0,
            std::memory_order_release);
        for (auto& position : delay.state->transitionPositions)
            position.store(0, std::memory_order_release);
        for (auto& mask : delay.state->transitionHandoffMasks)
            mask.store(0, std::memory_order_release);
        delay.transition.reset();
    };
    const juce::ScopedLock lock(pluginRequestLock);
    for (auto& graph : pluginRuntimeGraphs)
    {
        for (auto& track : graph.tracks)
        {
            for (auto& insert : track.inserts)
            {
                if (insert.bridge != nullptr)
                    insert.bridge->resetProcessing();
                if (insert.inProcess != nullptr)
                    insert.inProcess->reset();
                resetDelay(insert.failureDelay);
            }
            const auto resetRack = [](const auto& self, RackRuntimeNode& node) -> void
            {
                node.branchBuffer.clear();
                node.mixBuffer.clear();
                node.branchMidi.clear();
                node.mixMidi.clear();
                for (auto& child : node.children)
                    self(self, child);
            };
            for (auto& root : track.roots)
                resetRack(resetRack, root);
        }
    }
    for (auto& snapshot : snapshots)
    {
        for (auto& delay : snapshot.rackDelays)
            resetDelay(delay.compensation);
        for (auto& track : snapshot.tracks)
        {
            for (auto& source : track.sources)
                resetDelay(source.compensation);
            for (auto& route : track.routes)
                resetDelay(route.compensation);
            resetDelay(track.compensation);
        }
        resetDelay(snapshot.clickCompensation);
    }
    return true;
}

bool StudioAudioEngine::waitForPluginProcessingToStop(
    int timeoutMilliseconds) const
{
    for (auto waited = 0;
         waited < std::max(1, timeoutMilliseconds)
         && (audioCallbacksInFlight.load(std::memory_order_acquire) > 0
             || pluginControlOperationsInFlight.load(
                    std::memory_order_acquire)
                 > 0);
         ++waited)
    {
        juce::Thread::sleep(1);
    }
    return audioCallbacksInFlight.load(std::memory_order_acquire) == 0
        && pluginControlOperationsInFlight.load(
               std::memory_order_acquire)
            == 0;
}

void StudioAudioEngine::setMetronomeEnabled(bool enabled) noexcept
{
    if (renderInProgress.load(std::memory_order_acquire))
        return;
    metronomeEnabled.store(enabled, std::memory_order_release);
}

bool StudioAudioEngine::isPlaying() const noexcept
{
    return playing.load(std::memory_order_acquire);
}

bool StudioAudioEngine::isRecording() const noexcept
{
    return recordingAccepting.load(std::memory_order_acquire);
}

double StudioAudioEngine::positionSeconds() const noexcept
{
    return static_cast<double>(playheadSample.load(std::memory_order_acquire)) / currentSampleRate();
}

float StudioAudioEngine::leftPeak() const noexcept
{
    return outputLeftPeak.load(std::memory_order_relaxed);
}

float StudioAudioEngine::rightPeak() const noexcept
{
    return outputRightPeak.load(std::memory_order_relaxed);
}

double StudioAudioEngine::currentSampleRate() const noexcept
{
    return sampleRate.load(std::memory_order_acquire);
}

#if defined(STUDIO_DUO_TESTING)
juce::Result StudioAudioEngine::configureAudioForTesting(double rate, int blockSize)
{
    if (!std::isfinite(rate) || rate <= 0.0 || blockSize <= 0
        || blockSize > PluginBridgeSharedState::maxBlockSize)
        return juce::Result::fail("Synthetic audio configuration requires a valid sample rate and block size.");
    if (isPlaying() || isRecording() || pluginRuntimeTransitionPending())
        return juce::Result::fail("Stop synthetic playback and graph transitions before changing configuration.");
    sampleRate.store(rate, std::memory_order_release);
    deviceBlockSize.store(blockSize, std::memory_order_release);
    midiCollector.reset(rate);
    return juce::Result::ok();
}

juce::Result StudioAudioEngine::waitForSandboxDspForTesting()
{
    const juce::ScopedLock lock(pluginRequestLock);
    const auto& graph = pluginRuntimeGraphs[static_cast<std::size_t>(activePluginRuntime.load(std::memory_order_acquire))];
    for (const auto& track : graph.tracks)
        for (const auto& insert : track.inserts)
            if (insert.bridge != nullptr)
                if (const auto completed = insert.bridge->waitForPendingOutput(std::chrono::seconds(5)); completed.failed())
                    return juce::Result::fail(insert.name + ": " + completed.getErrorMessage());
    return juce::Result::ok();
}

void StudioAudioEngine::renderActiveBlockForTesting(juce::AudioBuffer<float>& output)
{
    juce::AudioIODeviceCallbackContext context;
    audioDeviceIOCallbackWithContext(nullptr, 0, output.getArrayOfWritePointers(),
        output.getNumChannels(), output.getNumSamples(), context);
}

int StudioAudioEngine::minimumRouteBufferCapacityForTesting() const noexcept
{
    const juce::ScopedLock lock(pluginRequestLock);
    const auto& snapshot = activeSnapshotTemplate != nullptr
        ? *activeSnapshotTemplate
        : snapshots.front();
    auto capacity = PluginBridgeSharedState::maxBlockSize;
    auto foundRoute = false;
    for (const auto& track : snapshot.tracks)
    {
        for (const auto& route : track.routes)
        {
            foundRoute = true;
            capacity = std::min(capacity,
                                route.processingBuffer.getNumSamples());
        }
    }
    return foundRoute ? capacity : 0;
}

double StudioAudioEngine::activeSnapshotSampleRateForTesting() const noexcept
{
    const juce::ScopedLock lock(pluginRequestLock);
    return activeSnapshotTemplate != nullptr
        ? activeSnapshotTemplate->sampleRate
        : snapshots.front().sampleRate;
}

int StudioAudioEngine::outputLatencySamplesForTesting() const noexcept
{
    const juce::ScopedLock lock(pluginRequestLock);
    return activeSnapshotTemplate != nullptr
        ? activeSnapshotTemplate->clickCompensation.delaySamples
        : snapshots.front().clickCompensation.delaySamples;
}

juce::AudioBuffer<float>
StudioAudioEngine::renderActiveBlockForTesting(int samples,
                                               int outputChannels)
{
    const auto channelCount = std::max(1, outputChannels);
    juce::AudioBuffer<float> output(
        channelCount,
        std::max(1, samples));
    output.clear();
    renderActiveBlockForTesting(output);
    return output;
}

juce::AudioBuffer<float>
StudioAudioEngine::renderActiveBlockWithInputForTesting(
    const juce::AudioBuffer<float>& input,
    int outputChannels)
{
    const auto samples = std::max(1, input.getNumSamples());
    const auto channelCount = std::max(1, outputChannels);
    juce::AudioBuffer<float> output(channelCount, samples);
    output.clear();
    std::vector<const float*> inputs;
    inputs.reserve(static_cast<std::size_t>(input.getNumChannels()));
    for (int channel = 0; channel < input.getNumChannels(); ++channel)
        inputs.push_back(input.getReadPointer(channel));
    std::vector<float*> outputs;
    outputs.reserve(static_cast<std::size_t>(channelCount));
    for (int channel = 0; channel < channelCount; ++channel)
        outputs.push_back(output.getWritePointer(channel));
    juce::AudioIODeviceCallbackContext context;
    audioDeviceIOCallbackWithContext(
        inputs.data(),
        static_cast<int>(inputs.size()),
        outputs.data(),
        channelCount,
        samples,
        context);
    return output;
}

juce::AudioBuffer<float>
StudioAudioEngine::renderActiveBlockWithMidiForTesting(
    const juce::MidiBuffer& midi,
    int samples,
    int outputChannels)
{
    testingMidiInput.clear();
    testingMidiInput.addEvents(
        midi,
        0,
        std::max(1, samples),
        0);
    auto output = renderActiveBlockForTesting(
        samples,
        outputChannels);
    testingMidiInput.clear();
    return output;
}

void StudioAudioEngine::setMidiCapturePublicationPauseForTesting(
    std::atomic<bool>* entered,
    const std::atomic<bool>* release) noexcept
{
    midiCapture.setPublicationPauseForTesting(entered, release);
}

void StudioAudioEngine::clearMidiEventsForTesting() noexcept
{
    testingMidiEventCount.store(0, std::memory_order_release);
}

std::vector<StudioAudioEngine::MidiEventForTesting>
StudioAudioEngine::takeMidiEventsForTesting()
{
    const auto count = std::min(
        testingMidiEventCount.exchange(
            0,
            std::memory_order_acq_rel),
        testingMidiEvents.size());
    std::vector<MidiEventForTesting> result;
    result.reserve(count);
    result.insert(
        result.end(),
        testingMidiEvents.cbegin(),
        testingMidiEvents.cbegin()
            + static_cast<std::ptrdiff_t>(count));
    return result;
}

std::uint64_t StudioAudioEngine::runtimeKeyForTesting(
    const juce::String& trackId) noexcept
{
    return runtimeKey(trackId);
}

std::uint64_t StudioAudioEngine::sourceReadCountForTesting() const noexcept
{
    return testingSourceReadCount.load(std::memory_order_relaxed);
}

void StudioAudioEngine::setMediaPreparationHookForTesting(std::function<void()> hook)
{
    testingMediaPreparationHook = std::move(hook);
}

StudioAudioEngine::PreparedAudioStorageForTesting
StudioAudioEngine::preparedAudioStorageForTesting() const
{
    const juce::ScopedLock lock(pluginRequestLock);
    PreparedAudioStorageForTesting result;
    std::set<const float*> buffers;
    const auto inspect = [&](const RenderSnapshot& snapshot)
    {
        for (const auto& track : snapshot.tracks)
            for (const auto& source : track.sources)
                for (const auto& clip : source.clips)
                {
                    ++result.references;
                    if (clip.samples != nullptr && clip.samples->getNumChannels() > 0
                        && buffers.insert(clip.samples->getReadPointer(0)).second)
                    {
                        ++result.distinctBuffers;
                        result.bytes += static_cast<std::uint64_t>(clip.samples->getNumChannels())
                            * static_cast<std::uint64_t>(clip.samples->getNumSamples()) * sizeof(float);
                    }
                }
    };
    for (const auto& snapshot : snapshots)
        inspect(snapshot);
    if (activeSnapshotTemplate != nullptr)
        inspect(*activeSnapshotTemplate);
    return result;
}

void StudioAudioEngine::processActiveBlockForTesting(int samples)
{
    juce::ignoreUnused(renderActiveBlockForTesting(samples));
}

bool StudioAudioEngine::simulatePluginCrashForTesting(
    const juce::String& insertId)
{
    const juce::ScopedLock lock(pluginRequestLock);
    auto& graph = pluginRuntimeGraphs[static_cast<std::size_t>(
        activePluginRuntime.load(std::memory_order_acquire))];
    for (auto& track : graph.tracks)
    {
        const auto insert = std::find_if(
            track.inserts.begin(),
            track.inserts.end(),
            [&insertId](const auto& candidate)
            {
                return candidate.insertId == insertId;
            });
        if (insert == track.inserts.end()
            || insert->bridge == nullptr)
            continue;
        insert->bridge->terminateWorkerForTesting();
        return true;
    }
    return false;
}

std::vector<float> StudioAudioEngine::delayTransitionForTesting(
    int previousDelay,
    int nextDelay,
    int outputSamples)
{
    constexpr auto quantum = 16;
    RenderSource::DelayCompensator delay;
    configureDelayCompensator(
        delay,
        previousDelay,
        quantum);
    juce::AudioBuffer<float> history(2, 64);
    for (int sample = 0; sample < history.getNumSamples(); ++sample)
    {
        const auto value = static_cast<float>(sample) / 100.0f;
        history.setSample(0, sample, value);
        history.setSample(1, sample, value);
    }
    applyDelayCompensation(
        history,
        history.getNumSamples(),
        delay);

    configureDelayCompensator(
        delay,
        nextDelay,
        quantum);
    juce::AudioBuffer<float> transition(
        2,
        std::max(1, outputSamples));
    for (int sample = 0;
         sample < transition.getNumSamples();
         ++sample)
    {
        const auto value =
            static_cast<float>(64 + sample) / 100.0f;
        transition.setSample(0, sample, value);
        transition.setSample(1, sample, value);
    }
    applyDelayCompensation(
        transition,
        transition.getNumSamples(),
        delay);

    std::vector<float> output(
        static_cast<std::size_t>(
            transition.getNumSamples()));
    std::copy_n(
        transition.getReadPointer(0),
        transition.getNumSamples(),
        output.begin());
    return output;
}

std::vector<float>
StudioAudioEngine::delayRefreshAfterTransitionForTesting(
    int previousDelay,
    int nextDelay)
{
    constexpr auto quantum = 16;
    RenderSource::DelayCompensator activeDelay;
    configureDelayCompensator(
        activeDelay,
        previousDelay,
        quantum);
    juce::AudioBuffer<float> history(2, 64);
    for (int sample = 0; sample < history.getNumSamples(); ++sample)
    {
        const auto value = static_cast<float>(sample) / 100.0f;
        history.setSample(0, sample, value);
        history.setSample(1, sample, value);
    }
    applyDelayCompensation(
        history,
        history.getNumSamples(),
        activeDelay);

    configureDelayCompensator(
        activeDelay,
        nextDelay,
        quantum);
    const auto immutableTemplate = activeDelay;
    const auto transitionSamples =
        std::max(0, nextDelay) + quantum;
    juce::AudioBuffer<float> transition(
        2,
        transitionSamples);
    for (int sample = 0;
         sample < transition.getNumSamples();
         ++sample)
    {
        const auto value =
            static_cast<float>(64 + sample) / 100.0f;
        transition.setSample(0, sample, value);
        transition.setSample(1, sample, value);
    }
    applyDelayCompensation(
        transition,
        transition.getNumSamples(),
        activeDelay);

    auto republishedDelay = immutableTemplate;
    configureDelayCompensator(
        republishedDelay,
        nextDelay,
        quantum);
    juce::AudioBuffer<float> followup(2, quantum);
    for (int sample = 0; sample < followup.getNumSamples(); ++sample)
    {
        const auto value = static_cast<float>(
            64 + transitionSamples + sample)
            / 100.0f;
        followup.setSample(0, sample, value);
        followup.setSample(1, sample, value);
    }
    applyDelayCompensation(
        followup,
        followup.getNumSamples(),
        republishedDelay);

    std::vector<float> output(
        static_cast<std::size_t>(quantum));
    std::copy_n(
        followup.getReadPointer(0),
        quantum,
        output.begin());
    return output;
}

std::vector<float>
StudioAudioEngine::retiredDelayGenerationForTesting()
{
    constexpr auto quantum = 16;
    RenderSource::DelayCompensator firstGeneration;
    configureDelayCompensator(
        firstGeneration,
        4,
        quantum);
    juce::AudioBuffer<float> history(2, 64);
    for (int sample = 0; sample < history.getNumSamples(); ++sample)
    {
        const auto value = static_cast<float>(sample) / 100.0f;
        history.setSample(0, sample, value);
        history.setSample(1, sample, value);
    }
    applyDelayCompensation(
        history,
        history.getNumSamples(),
        firstGeneration);

    configureDelayCompensator(
        firstGeneration,
        8,
        quantum,
        0);
    juce::AudioBuffer<float> initialTransition(2, 4);
    for (int sample = 0;
         sample < initialTransition.getNumSamples();
         ++sample)
    {
        const auto value =
            static_cast<float>(64 + sample) / 100.0f;
        initialTransition.setSample(0, sample, value);
        initialTransition.setSample(1, sample, value);
    }
    applyDelayCompensation(
        initialTransition,
        initialTransition.getNumSamples(),
        firstGeneration);

    auto retiredGeneration = firstGeneration;
    auto secondGeneration = firstGeneration;
    configureDelayCompensator(
        secondGeneration,
        8,
        quantum,
        1);
    auto thirdGeneration = secondGeneration;
    configureDelayCompensator(
        thirdGeneration,
        8,
        quantum,
        2);

    juce::AudioBuffer<float> retiredOutput(2, 1);
    retiredOutput.setSample(0, 0, 0.68f);
    retiredOutput.setSample(1, 0, 0.68f);
    applyDelayCompensation(
        retiredOutput,
        1,
        retiredGeneration);

    juce::AudioBuffer<float> thirdOutput(2, 1);
    thirdOutput.setSample(0, 0, 0.69f);
    thirdOutput.setSample(1, 0, 0.69f);
    applyDelayCompensation(
        thirdOutput,
        1,
        thirdGeneration);
    return {
        retiredOutput.getSample(0, 0),
        thirdOutput.getSample(0, 0)
    };
}

std::array<int, 2>
StudioAudioEngine::snapshotPublicationSlotsForTesting()
{
    StudioAudioEngine engine;
    engine.activeSnapshot.store(0, std::memory_order_release);
    engine.activeRenderPair.store(
        renderPair(0, 0, 0),
        std::memory_order_release);
    std::atomic<bool> readerReady { false };
    std::atomic<bool> releaseReader { false };
    std::thread retiredReader(
        [&engine, &readerReady, &releaseReader]
        {
            engine.snapshotReaders[0].fetch_add(
                1,
                std::memory_order_seq_cst);
            readerReady.store(true, std::memory_order_release);
            while (!releaseReader.load(std::memory_order_acquire))
                std::this_thread::yield();
            engine.snapshotReaders[0].fetch_sub(
                1,
                std::memory_order_seq_cst);
        });
    while (!readerReady.load(std::memory_order_acquire))
        std::this_thread::yield();

    const auto secondGeneration =
        engine.chooseWritableSnapshot();
    engine.activeSnapshot.store(
        secondGeneration,
        std::memory_order_release);
    engine.activeRenderPair.store(
        renderPair(0, secondGeneration, 0),
        std::memory_order_release);
    const auto thirdGeneration =
        engine.chooseWritableSnapshot();

    releaseReader.store(true, std::memory_order_release);
    retiredReader.join();
    return { secondGeneration, thirdGeneration };
}

float StudioAudioEngine::delayPublicationHandoffForTesting()
{
    constexpr auto quantum = 16;
    RenderSource::DelayCompensator sourceGeneration;
    configureDelayCompensator(
        sourceGeneration,
        4,
        quantum);
    juce::AudioBuffer<float> history(2, 64);
    for (int sample = 0; sample < history.getNumSamples(); ++sample)
    {
        const auto value = static_cast<float>(sample) / 100.0f;
        history.setSample(0, sample, value);
        history.setSample(1, sample, value);
    }
    applyDelayCompensation(
        history,
        history.getNumSamples(),
        sourceGeneration);
    configureDelayCompensator(
        sourceGeneration,
        8,
        quantum,
        0);
    juce::AudioBuffer<float> initialTransition(2, 4);
    for (int sample = 0;
         sample < initialTransition.getNumSamples();
         ++sample)
    {
        const auto value =
            static_cast<float>(64 + sample) / 100.0f;
        initialTransition.setSample(0, sample, value);
        initialTransition.setSample(1, sample, value);
    }
    applyDelayCompensation(
        initialTransition,
        initialTransition.getNumSamples(),
        sourceGeneration);

    auto destinationGeneration = sourceGeneration;
    configureDelayCompensator(
        destinationGeneration,
        8,
        quantum,
        1);

    juce::AudioBuffer<float> sourceAdvance(2, 1);
    sourceAdvance.setSample(0, 0, 0.68f);
    sourceAdvance.setSample(1, 0, 0.68f);
    applyDelayCompensation(
        sourceAdvance,
        1,
        sourceGeneration);
    mergeDelayTransitionProgress(
        destinationGeneration,
        0);

    juce::AudioBuffer<float> destinationOutput(2, 1);
    destinationOutput.setSample(0, 0, 0.69f);
    destinationOutput.setSample(1, 0, 0.69f);
    applyDelayCompensation(
        destinationOutput,
        1,
        destinationGeneration);
    return destinationOutput.getSample(0, 0);
}
#endif

std::vector<StudioAudioEngine::RecordingProgress> StudioAudioEngine::recordingProgress() const
{
    const auto count = activeRecorderCount.load(std::memory_order_acquire);
    std::vector<RecordingProgress> progress;
    progress.reserve(static_cast<std::size_t>(count));
    for (int index = 0; index < count; ++index)
    {
        const auto& recorder = recorders[static_cast<std::size_t>(index)];
        progress.push_back(recorder != nullptr
                               ? RecordingProgress {
                                   recorder->capturedDurationSeconds(),
                                   recorder->waveform()
                               }
                               : RecordingProgress {});
    }
    return progress;
}

double StudioAudioEngine::midiRecordingDurationSeconds() const noexcept
{
    if (!midiRecordingActive.load(std::memory_order_acquire))
        return 0.0;
    const auto start = midiRecordingCaptureStartStreamSample.load(
        std::memory_order_relaxed);
    const auto capturedEnd = midiRecordingCompletedStreamSample.load(
        std::memory_order_acquire);
    return static_cast<double>(std::max<std::int64_t>(
               0,
               capturedEnd - start))
        / currentSampleRate();
}

std::vector<StudioAudioEngine::PluginRuntimeStatus>
StudioAudioEngine::pluginRuntimeStatuses()
{
    const juce::ScopedLock graphLock(pluginRequestLock);
    const auto runtimeIndex = activePluginRuntime.load(
        std::memory_order_acquire);
    const auto& graph = pluginRuntimeGraphs[static_cast<std::size_t>(
        runtimeIndex)];
    auto timingChanged = false;
    auto parameterLayoutChanged = false;
    const auto layoutDiffers = [](
        const auto& previous,
        const auto& current)
    {
        if (previous.size() != current.size())
            return true;
        for (std::size_t index = 0;
             index < previous.size();
             ++index)
        {
            if (previous[index].index != current[index].index
                || previous[index].id != current[index].id
                || previous[index].automatable
                    != current[index].automatable
                || previous[index].steps != current[index].steps)
                return true;
        }
        return false;
    };
    {
        const juce::ScopedLock statusLock(pluginStatusLock);
        for (auto& status : pluginStatuses)
        {
            if (status.state != PluginRuntimeStatus::State::ready)
                continue;

            for (const auto& track : graph.tracks)
            {
                const auto insert = std::find_if(
                    track.inserts.cbegin(),
                    track.inserts.cend(),
                    [&status](const auto& candidate)
                    {
                        return candidate.insertId == status.insertId;
                    });
                if (insert == track.inserts.cend())
                    continue;
                if (insert->inProcess == nullptr
                    && (insert->bridge == nullptr
                        || !insert->bridge->isReady()))
                {
                    status.state = PluginRuntimeStatus::State::failed;
                    status.message = "Sandbox worker disconnected";
                    break;
                }

                const auto latency = insert->inProcess != nullptr
                    ? insert->inProcess->getLatencySamples()
                    : insert->bridge->reportedLatencySamples();
                const auto tail = insert->inProcess != nullptr
                    ? insert->inProcess->getTailLengthSeconds()
                    : insert->bridge->reportedTailSeconds();
                if (latency != status.latencySamples
                    || std::abs(tail - status.tailSeconds) > 0.000001)
                {
                    status.latencySamples = latency;
                    status.tailSeconds = tail;
                    const auto request = std::find_if(
                        activePluginRequests.begin(),
                        activePluginRequests.end(),
                        [&status](const auto& candidate)
                        {
                            return candidate.insertId == status.insertId;
                        });
                    if (request != activePluginRequests.end())
                    {
                        request->latencySamples = latency;
                        request->tailSeconds = tail;
                        timingChanged = true;
                    }
                }
                if (insert->inProcess != nullptr)
                {
                    std::vector<PluginParameterDescriptor> parameters;
                    const auto& hosted =
                        insert->inProcess->getParameters();
                    parameters.reserve(
                        static_cast<std::size_t>(hosted.size()));
                    for (int index = 0; index < hosted.size(); ++index)
                    {
                        const auto* parameter = hosted[index];
                        const auto* identified = dynamic_cast<
                            const juce::HostedAudioProcessorParameter*>(
                            parameter);
                        const auto* ranged = dynamic_cast<
                            const juce::RangedAudioParameter*>(
                            parameter);
                        parameters.push_back({
                            index,
                            identified != nullptr
                                ? identified->getParameterID()
                                : ranged != nullptr
                                ? ranged->paramID
                                : juce::String(index),
                            parameter->getName(128),
                            parameter->getValue(),
                            parameter->isAutomatable(),
                            parameter->isDiscrete() ? std::max(2, parameter->getNumSteps()) : 0
                        });
                    }
                    parameterLayoutChanged =
                        parameterLayoutChanged
                        || layoutDiffers(
                            status.parameters,
                            parameters);
                    status.parameters = std::move(parameters);
                }
                else if (insert->bridge != nullptr)
                {
                    auto parameters =
                        insert->bridge->parameterDescriptors();
                    parameterLayoutChanged =
                        parameterLayoutChanged
                        || layoutDiffers(
                            status.parameters,
                            parameters);
                    status.parameters = std::move(parameters);
                }
                break;
            }
        }
    }
    if (timingChanged || parameterLayoutChanged)
    {
        const juce::ScopedLock statusLock(pluginStatusLock);
        if (parameterLayoutChanged
            && activeSnapshotTemplate != nullptr)
        {
            resolvePluginAutomationParameterIds(
                *activeSnapshotTemplate,
                pluginStatuses);
        }
        if (timingChanged)
        {
            ++pluginSnapshotRefreshRevision;
            pluginSnapshotRefreshPending = true;
        }
        if (pluginSnapshotRefreshPending)
            startPluginSnapshotRefreshLocked();
    }
    else if (pluginSnapshotRefreshPending)
        startPluginSnapshotRefreshLocked();
    const juce::ScopedLock statusLock(pluginStatusLock);
    return pluginStatuses;
}

std::vector<StudioAudioEngine::TrackMeterSnapshot>
StudioAudioEngine::trackMeterSnapshots() const
{
    const juce::ScopedLock lock(meterLock);
    std::vector<TrackMeterSnapshot> result;
    for (const auto& slot : meterSlots)
    {
        if (slot.trackId.isEmpty())
            continue;
        result.push_back({
            slot.trackId,
            slot.preFaderLeft.load(std::memory_order_relaxed),
            slot.preFaderRight.load(std::memory_order_relaxed),
            slot.postFaderLeft.load(std::memory_order_relaxed),
            slot.postFaderRight.load(std::memory_order_relaxed)
        });
    }
    return result;
}

std::vector<StudioAudioEngine::PluginStateCapture>
StudioAudioEngine::capturePluginStates(int timeoutMilliseconds, const std::vector<juce::String>& trackIds)
{
    const auto timeout = std::max(1, timeoutMilliseconds);
    std::vector<PluginStateCapture> captures;
    if (renderInProgress.load(std::memory_order_acquire))
    {
        PluginStateCapture capture;
        capture.result = juce::Result::fail(
            "Wait for the active render to finish before saving plugin state.");
        captures.push_back(std::move(capture));
        return captures;
    }
    auto expectedOperation = 0;
    if (!exclusiveAudioOperation.compare_exchange_strong(
            expectedOperation,
            2,
            std::memory_order_acq_rel))
    {
        PluginStateCapture capture;
        capture.result = juce::Result::fail(
            expectedOperation == 1
                ? "Stop and finalize recording before saving plugin state."
                : "Another plugin state operation is already running.");
        captures.push_back(std::move(capture));
        return captures;
    }
    if (isRecording()
        || activeRecorderCount.load(std::memory_order_acquire) > 0
        || recordingFinalizing.load(std::memory_order_acquire))
    {
        exclusiveAudioOperation.store(0, std::memory_order_release);
        PluginStateCapture capture;
        capture.result = juce::Result::fail(
            "Stop and finalize recording before saving plugin state.");
        captures.push_back(std::move(capture));
        return captures;
    }
    struct CaptureState
    {
        std::mutex mutex;
        std::condition_variable condition;
        std::vector<PluginStateCapture> captures;
        bool completed = false;
        std::atomic<bool> cancelled { false };
    };
    const auto state = std::make_shared<CaptureState>();
    {
        const juce::ScopedLock requestGuard(pluginRequestLock);
        if (pluginBuilderRunning
            || hasPendingPluginRequest
            || desiredPluginFingerprint != activePluginFingerprint
            || pluginStateCapturePending)
        {
            PluginStateCapture capture;
            capture.result = juce::Result::fail(
                "Wait for plugin loading to finish before saving.");
            captures.push_back(std::move(capture));
            exclusiveAudioOperation.store(
                0,
                std::memory_order_release);
            return captures;
        }
        pluginStateCapturePending = true;
        pluginRuntimeBuilder.addJob(
            [this, state, timeout, selectedTracks = trackIds]
            {
                auto runtimeCaptures =
                    capturePluginStatesOnRuntimeThread(timeout, selectedTracks, &state->cancelled);
                auto closePendingEditors = false;
                {
                    const juce::ScopedLock completionGuard(
                        pluginRequestLock);
                    pluginStateCapturePending = false;
                    closePendingEditors =
                        pendingEditorCloseRequired;
                    pendingEditorCloseRequired = false;
                }
                if (closePendingEditors)
                    closeInProcessEditorsBeforeRuntimeChange();
                exclusiveAudioOperation.store(
                    0,
                    std::memory_order_release);
                {
                    const std::lock_guard stateGuard(state->mutex);
                    state->captures = std::move(runtimeCaptures);
                    state->completed = true;
                }
                state->condition.notify_one();
            });
    }

    const auto waitMilliseconds = static_cast<int>(
        std::clamp<std::int64_t>(
            static_cast<std::int64_t>(timeout)
                * static_cast<std::int64_t>(maximumRecordingTracks),
            5000,
            120000));
    auto completed = false;
#if JUCE_MODAL_LOOPS_PERMITTED
    if (auto* messages =
            juce::MessageManager::getInstanceWithoutCreating();
        messages != nullptr && messages->isThisTheMessageThread())
    {
        const auto deadline = std::chrono::steady_clock::now()
            + std::chrono::milliseconds(waitMilliseconds);
        while (std::chrono::steady_clock::now() < deadline)
        {
            {
                const std::lock_guard stateGuard(state->mutex);
                if (state->completed)
                {
                    completed = true;
                    break;
                }
            }
            messages->runDispatchLoopUntil(5);
        }
    }
    else
#endif
    {
        std::unique_lock stateLock(state->mutex);
        completed = state->condition.wait_for(
            stateLock,
            std::chrono::milliseconds(waitMilliseconds),
            [state] { return state->completed; });
    }
    if (!completed)
    {
        state->cancelled.store(true, std::memory_order_release);
        PluginStateCapture capture;
        capture.result = juce::Result::fail(
            "Plugin state capture timed out.");
        captures.push_back(std::move(capture));
        return captures;
    }
    return std::move(state->captures);
}

std::vector<StudioAudioEngine::PluginStateCapture>
StudioAudioEngine::capturePluginStatesOnRuntimeThread(
    int timeoutMilliseconds, const std::vector<juce::String>& trackIds,
    const std::atomic<bool>* cancelled)
{
    const auto timeout = std::max(1, timeoutMilliseconds);
    pluginStateOperationActive.store(true, std::memory_order_release);
    struct StateOperationScope
    {
        ~StateOperationScope()
        {
            active.store(false, std::memory_order_release);
        }

        std::atomic<bool>& active;
    } stateOperationScope { pluginStateOperationActive };

    std::vector<PluginStateCapture> captures;
    if (!waitForPluginProcessingToStop(timeout))
    {
        PluginStateCapture capture;
        capture.result = juce::Result::fail(
            "Audio processing did not stop before plugin state capture.");
        captures.push_back(std::move(capture));
        return captures;
    }

    auto& graph = pluginRuntimeGraphs[static_cast<std::size_t>(
        activePluginRuntime.load(std::memory_order_acquire))];
    for (auto& track : graph.tracks)
    {
        if (!trackIds.empty() && std::find(trackIds.begin(), trackIds.end(), track.trackId) == trackIds.end())
            continue;
        for (auto& insert : track.inserts)
        {
            if (cancelled != nullptr && cancelled->load(std::memory_order_acquire))
                return captures;
            PluginStateCapture capture;
            capture.trackId = track.trackId;
            capture.insertId = insert.insertId;
            capture.name = insert.name;
            if (insert.bridge != nullptr)
            {
                capture.result = insert.bridge->requestState(
                    capture.state,
                    std::chrono::milliseconds(timeout));
                capture.preservePreviousState =
                    capture.result.failed()
                    && !capture.result.getErrorMessage().startsWith(
                        "Plugin state save failed:");
            }
            else if (insert.inProcess != nullptr)
            {
                juce::MemoryBlock processorState;
                if (auto* validated =
                        dynamic_cast<ValidatedPluginStateTarget*>(
                            insert.inProcess.get()))
                {
                    capture.result =
                        validated->saveValidatedState(processorState);
                    if (capture.result.failed())
                    {
                        captures.push_back(std::move(capture));
                        continue;
                    }
                }
                else
                {
                    insert.inProcess->getStateInformation(
                        processorState);
                }
                if (insert.araDocument != nullptr)
                {
                    juce::MemoryBlock araState;
                    capture.result = insert.araDocument->archive(araState);
                    if (capture.result.failed())
                    {
                        captures.push_back(std::move(capture));
                        continue;
                    }
                    capture.state = AraDocumentHost::packState(
                        processorState,
                        araState);
                }
                else
                {
                    capture.state = std::move(processorState);
                }
            }
            else
            {
                capture.result = juce::Result::fail(
                    "The plugin runtime is unavailable.");
                capture.preservePreviousState = true;
            }
            captures.push_back(std::move(capture));
        }
    }
    return captures;
}

StudioAudioEngine::AraPreservationResult
StudioAudioEngine::preserveLiveAraStates(
    std::vector<PluginRuntimeRequest>& requests)
{
    const auto hasAraRequest = std::any_of(
        requests.cbegin(),
        requests.cend(),
        [](const auto& request)
        {
            return request.bridgeMode
                == PluginBridgeMode::araCompatibility;
        });
    std::vector<PluginRuntimeRequest> previousRequests;
    std::map<juce::String, std::uint64_t> previousOrigins;
    {
        const juce::ScopedLock lock(pluginRequestLock);
        previousRequests = activePluginRequests;
        previousOrigins = activePluginStateOrigins;
    }
    const auto rackSignature = [](const std::vector<PluginRuntimeRequest>& value)
    {
        juce::String signature;
        for (const auto& request : value)
            signature << request.trackId << ":" << request.insertId << ":"
                      << static_cast<int>(request.kind) << ":" << request.containerId << ":"
                      << (request.bypassed ? "b" : "e") << ":"
                      << juce::String(request.gainDecibels, 6) << ";";
        return signature;
    };
    const auto hasRack = [](const auto& value)
    {
        return std::any_of(value.cbegin(), value.cend(),
                          [](const auto& request) { return request.kind != PluginInsertKind::plugin; });
    };
    const auto rackChanged = (hasRack(requests) || hasRack(previousRequests))
        && rackSignature(requests) != rackSignature(previousRequests);
    if (!hasAraRequest && !rackChanged)
        return {};
    auto expectedOperation = 0;
    if (!exclusiveAudioOperation.compare_exchange_strong(
            expectedOperation,
            2,
            std::memory_order_acq_rel))
    {
        return {
            expectedOperation == 1
                ? AraPreservationResult::Status::recordingBlocked
                : AraPreservationResult::Status::failed,
            expectedOperation == 1
                ? "Stop and finalize recording before rebuilding racks or ARA processors."
                : "Another plugin state operation is already running."
        };
    }
    struct ExclusiveOperationScope
    {
        ~ExclusiveOperationScope()
        {
            operation.store(0, std::memory_order_release);
        }

        std::atomic<int>& operation;
    } exclusiveScope { exclusiveAudioOperation };
    if (recordingAccepting.load(std::memory_order_acquire)
        || activeRecorderCount.load(std::memory_order_acquire) > 0
        || recordingFinalizing.load(std::memory_order_acquire))
    {
        return {
            AraPreservationResult::Status::recordingBlocked,
            "Stop and finalize recording before rebuilding racks or ARA processors."
        };
    }

    pluginStateOperationActive.store(true, std::memory_order_release);
    struct StateOperationScope
    {
        ~StateOperationScope()
        {
            active.store(false, std::memory_order_release);
        }

        std::atomic<bool>& active;
    } stateOperationScope { pluginStateOperationActive };

    if (!waitForPluginProcessingToStop(2000))
    {
        return {
            AraPreservationResult::Status::failed,
            "Audio processing did not stop before preserving ARA state."
        };
    }

    auto& graph = pluginRuntimeGraphs[static_cast<std::size_t>(
        activePluginRuntime.load(std::memory_order_acquire))];
    for (auto& request : requests)
    {
        if (request.kind != PluginInsertKind::plugin)
            continue;
        const auto previous = std::find_if(previousRequests.cbegin(), previousRequests.cend(),
            [&request](const auto& candidate) { return candidate.insertId == request.insertId; });
        const auto origin = previousOrigins.find(request.insertId);
        const auto preserveRackState = rackChanged && previous != previousRequests.cend()
            && origin != previousOrigins.cend() && origin->second == pluginStateHash(request.state)
            && previous->bridgeMode == request.bridgeMode
            && previous->nonRealtime == request.nonRealtime
            && previous->lastOutputBus == request.lastOutputBus
            && previous->deviceIdentifier == request.deviceIdentifier
            && previous->description.has_value() == request.description.has_value()
            && (!request.description.has_value()
                || previous->description->createIdentifierString()
                    == request.description->createIdentifierString());
        if (request.bridgeMode != PluginBridgeMode::araCompatibility && !preserveRackState)
            continue;
        if (preserveRackState)
            request.state = previous->state;
        for (auto& track : graph.tracks)
        {
            const auto insert = std::find_if(
                track.inserts.begin(),
                track.inserts.end(),
                [&request](const auto& candidate)
                {
                    return candidate.insertId == request.insertId;
                });
            if (insert == track.inserts.end())
            {
                continue;
            }

            juce::MemoryBlock processorState;
            if (insert->bridge != nullptr)
            {
                const auto result = insert->bridge->requestState(
                    processorState, std::chrono::milliseconds(2000));
                if (result.failed())
                    return { AraPreservationResult::Status::failed,
                             insert->name + ": could not preserve rack plugin state: "
                                 + result.getErrorMessage() };
                request.state = std::move(processorState);
                break;
            }
            if (insert->inProcess == nullptr)
                continue;
            if (auto* validated = dynamic_cast<ValidatedPluginStateTarget*>(insert->inProcess.get()))
            {
                const auto result = validated->saveValidatedState(processorState);
                if (result.failed())
                    return { AraPreservationResult::Status::failed,
                             insert->name + ": could not preserve rack plugin state: "
                                 + result.getErrorMessage() };
            }
            else
                insert->inProcess->getStateInformation(processorState);
            if (insert->araDocument == nullptr)
            {
                request.state = std::move(processorState);
                break;
            }
            juce::MemoryBlock araState;
            if (const auto result =
                    insert->araDocument->archive(araState);
                result.failed())
            {
                return {
                    AraPreservationResult::Status::failed,
                    insert->name
                        + ": could not preserve live ARA state: "
                        + result.getErrorMessage()
                };
            }
            request.state = AraDocumentHost::packState(
                processorState,
                araState);
            break;
        }
    }
    return {};
}

bool StudioAudioEngine::setPluginParameter(
    const juce::String& insertId,
    int parameterIndex,
    float normalizedValue,
    juce::String& error)
{
    if (renderInProgress.load(std::memory_order_acquire))
    {
        error = "Wait for the active render to finish.";
        return false;
    }
    if (!beginPluginControlOperation())
    {
        error = "Wait for plugin state processing to finish.";
        return false;
    }
    AtomicCounterScope controlScope {
        pluginControlOperationsInFlight
    };
    if (parameterIndex < 0)
    {
        error = "Plugin parameter index cannot be negative.";
        return false;
    }
    const auto value = juce::jlimit(0.0f, 1.0f, normalizedValue);
    {
        const juce::ScopedLock lock(pluginRequestLock);
        auto& graph = pluginRuntimeGraphs[static_cast<std::size_t>(
            activePluginRuntime.load(std::memory_order_acquire))];
        for (auto& track : graph.tracks)
        {
            const auto insert = std::find_if(
                track.inserts.begin(),
                track.inserts.end(),
                [&insertId](const auto& candidate)
                {
                    return candidate.insertId == insertId;
                });
            if (insert == track.inserts.end())
                continue;
            if (insert->bridge != nullptr)
            {
                if (!insert->bridge->setParameter(parameterIndex, value))
                {
                    error = "Could not send the parameter to the plugin worker.";
                    return false;
                }
            }
            else if (insert->inProcess != nullptr
                     && parameterIndex
                         < insert->inProcess->getParameters().size())
            {
                insert->inProcess->getParameters()[parameterIndex]
                    ->setValueNotifyingHost(value);
            }
            else
            {
                error = "The plugin parameter is unavailable.";
                return false;
            }

            const juce::ScopedLock statusLock(pluginStatusLock);
            for (auto& status : pluginStatuses)
            {
                if (status.insertId != insertId)
                    continue;
                const auto parameter = std::find_if(
                    status.parameters.begin(),
                    status.parameters.end(),
                    [parameterIndex](const auto& candidate)
                    {
                        return candidate.index == parameterIndex;
                    });
                if (parameter != status.parameters.end())
                    parameter->value = value;
                break;
            }
            return true;
        }
    }
    error = "The plugin runtime is unavailable.";
    return false;
}

juce::Result StudioAudioEngine::showPluginEditor(
    const juce::String& insertId)
{
    if (renderInProgress.load(std::memory_order_acquire))
        return juce::Result::fail(
            "Wait for the active render to finish.");
    if (!beginPluginControlOperation())
        return juce::Result::fail(
            "Wait for plugin state processing to finish.");
    AtomicCounterScope controlScope {
        pluginControlOperationsInFlight
    };
    std::shared_ptr<PluginBridgeClient> bridge;
    std::shared_ptr<juce::AudioProcessor> processor;
    auto editorName = juce::String();
    {
        const juce::ScopedLock lock(pluginRequestLock);
        auto& graph = pluginRuntimeGraphs[static_cast<std::size_t>(
            activePluginRuntime.load(std::memory_order_acquire))];
        for (auto& track : graph.tracks)
        {
            const auto insert = std::find_if(
                track.inserts.begin(),
                track.inserts.end(),
                [&insertId](const auto& candidate)
                {
                    return candidate.insertId == insertId;
                });
            if (insert == track.inserts.end())
                continue;
            if (insert->bridge != nullptr)
                bridge = insert->bridge;
            else
                processor = insert->inProcess;
            editorName = insert->name;
            break;
        }
    }
    if (bridge != nullptr)
        return bridge->showEditor();
    if (processor == nullptr)
        return juce::Result::fail(
            "The plugin runtime is unavailable.");
    if (juce::MessageManager::getInstanceWithoutCreating() == nullptr
        || !juce::MessageManager::getInstance()->isThisTheMessageThread())
    {
        return juce::Result::fail(
            "In-process plugin editors must open on the message thread.");
    }

    const juce::ScopedLock editorGuard(editorLock);
    auto& session = editorSessions[insertId];
    if (session.processor != processor)
    {
        session.window.reset();
        session.processor.reset();
    }
    session.processor = processor;
    if (session.window == nullptr)
    {
        juce::String error;
        session.window = PluginEditorWindow::create(
            *processor,
            editorName,
            error);
        if (session.window == nullptr)
        {
            editorSessions.erase(insertId);
            return juce::Result::fail(error);
        }
    }
    session.window->showEditor();
    return juce::Result::ok();
}

juce::Result StudioAudioEngine::hidePluginEditor(
    const juce::String& insertId)
{
    if (renderInProgress.load(std::memory_order_acquire))
        return juce::Result::fail(
            "Wait for the active render to finish.");
    if (!beginPluginControlOperation())
        return juce::Result::fail(
            "Wait for plugin state processing to finish.");
    AtomicCounterScope controlScope {
        pluginControlOperationsInFlight
    };
    if (juce::MessageManager::getInstanceWithoutCreating() != nullptr
        && juce::MessageManager::getInstance()->isThisTheMessageThread())
    {
        const juce::ScopedLock editorGuard(editorLock);
        const auto session = editorSessions.find(insertId);
        if (session != editorSessions.end())
        {
            session->second.window->hideEditor();
            return juce::Result::ok();
        }
    }

    std::shared_ptr<PluginBridgeClient> bridge;
    auto foundInsert = false;
    {
        const juce::ScopedLock lock(pluginRequestLock);
        auto& graph = pluginRuntimeGraphs[static_cast<std::size_t>(
            activePluginRuntime.load(std::memory_order_acquire))];
        for (auto& track : graph.tracks)
        {
            const auto insert = std::find_if(
                track.inserts.begin(),
                track.inserts.end(),
                [&insertId](const auto& candidate)
                {
                    return candidate.insertId == insertId;
                });
            if (insert == track.inserts.end())
                continue;
            foundInsert = true;
            bridge = insert->bridge;
            break;
        }
    }
    if (bridge != nullptr)
        return bridge->hideEditor();
    return foundInsert
        ? juce::Result::ok()
        : juce::Result::fail("The plugin insert is unavailable.");
}

juce::Result StudioAudioEngine::focusPluginEditor(
    const juce::String& insertId)
{
    if (renderInProgress.load(std::memory_order_acquire))
        return juce::Result::fail(
            "Wait for the active render to finish.");
    if (!beginPluginControlOperation())
        return juce::Result::fail(
            "Wait for plugin state processing to finish.");
    AtomicCounterScope controlScope {
        pluginControlOperationsInFlight
    };
    if (juce::MessageManager::getInstanceWithoutCreating() != nullptr
        && juce::MessageManager::getInstance()->isThisTheMessageThread())
    {
        const juce::ScopedLock editorGuard(editorLock);
        const auto session = editorSessions.find(insertId);
        if (session != editorSessions.end())
        {
            session->second.window->focusEditor();
            return juce::Result::ok();
        }
    }
    std::shared_ptr<PluginBridgeClient> bridge;
    {
        const juce::ScopedLock lock(pluginRequestLock);
        auto& graph = pluginRuntimeGraphs[static_cast<std::size_t>(
            activePluginRuntime.load(std::memory_order_acquire))];
        for (auto& track : graph.tracks)
        {
            const auto insert = std::find_if(
                track.inserts.begin(),
                track.inserts.end(),
                [&insertId](const auto& candidate)
                {
                    return candidate.insertId == insertId;
                });
            if (insert == track.inserts.end())
                continue;
            bridge = insert->bridge;
            break;
        }
    }
    if (bridge != nullptr)
        return bridge->focusEditor();
    return showPluginEditor(insertId);
}

juce::Result StudioAudioEngine::resizePluginEditor(
    const juce::String& insertId,
    int width,
    int height)
{
    if (renderInProgress.load(std::memory_order_acquire))
        return juce::Result::fail(
            "Wait for the active render to finish.");
    if (!beginPluginControlOperation())
        return juce::Result::fail(
            "Wait for plugin state processing to finish.");
    AtomicCounterScope controlScope {
        pluginControlOperationsInFlight
    };
    if (juce::MessageManager::getInstanceWithoutCreating() != nullptr
        && juce::MessageManager::getInstance()->isThisTheMessageThread())
    {
        const juce::ScopedLock editorGuard(editorLock);
        const auto session = editorSessions.find(insertId);
        if (session != editorSessions.end())
        {
            return session->second.window->resizeEditor(width, height)
                ? juce::Result::ok()
                : juce::Result::fail(
                      "Plugin editor dimensions must be positive.");
        }
    }

    std::shared_ptr<PluginBridgeClient> bridge;
    {
        const juce::ScopedLock lock(pluginRequestLock);
        auto& graph = pluginRuntimeGraphs[static_cast<std::size_t>(
            activePluginRuntime.load(std::memory_order_acquire))];
        for (auto& track : graph.tracks)
        {
            const auto insert = std::find_if(
                track.inserts.begin(),
                track.inserts.end(),
                [&insertId](const auto& candidate)
                {
                    return candidate.insertId == insertId;
                });
            if (insert != track.inserts.end())
            {
                bridge = insert->bridge;
                break;
            }
        }
    }
    return bridge != nullptr
        ? bridge->resizeEditor(width, height)
        : juce::Result::fail("The plugin editor is not open.");
}

std::uint64_t StudioAudioEngine::pluginLateBlockCount() const noexcept
{
    return pluginLateBlocks.load(std::memory_order_relaxed);
}

std::uint64_t
StudioAudioEngine::pluginAutomationEventDropCount() const noexcept
{
    return pluginAutomationEventsDropped.load(
        std::memory_order_relaxed);
}

std::uint64_t StudioAudioEngine::pluginRackMidiEventDropCount() const noexcept
{
    return pluginRackMidiEventsDropped.load(std::memory_order_relaxed);
}

bool StudioAudioEngine::pluginRuntimeTransitionPending() const
{
    const juce::ScopedLock lock(pluginRequestLock);
    return pluginBuilderRunning
        || hasPendingPluginRequest
        || pluginSnapshotRefreshPending
        || pluginSnapshotRefreshRunning
        || desiredPluginFingerprint != activePluginFingerprint;
}

juce::Result StudioAudioEngine::forcePluginRuntimeReload(
    const Project& project,
    std::vector<PluginRuntimeRequest> pluginRequests,
    juce::String insertId)
{
    return forcePluginRuntimeReloadInternal(
        project,
        std::move(pluginRequests),
        std::move(insertId),
        false);
}

juce::Result StudioAudioEngine::forcePluginRuntimeReloadInternal(
    const Project& project,
    std::vector<PluginRuntimeRequest> pluginRequests,
    juce::String insertId,
    bool renderOwned)
{
    juce::ignoreUnused(insertId);
    juce::String previousDesiredFingerprint;
    std::uint64_t previousDesiredGeneration = 0;
    const auto previousMetronome = metronomeEnabled.load(
        std::memory_order_acquire);
    {
        const juce::ScopedLock lock(pluginRequestLock);
        previousDesiredFingerprint = desiredPluginFingerprint;
        previousDesiredGeneration = desiredPluginGeneration;
        desiredPluginFingerprint.clear();
    }
    const auto result = updateProjectInternal(
        project,
        std::move(pluginRequests),
        renderOwned);
    if (result.failed())
    {
        metronomeEnabled.store(previousMetronome,
                               std::memory_order_release);
        const juce::ScopedLock lock(pluginRequestLock);
        if (desiredPluginFingerprint.isEmpty()
            && desiredPluginGeneration == previousDesiredGeneration)
        {
            desiredPluginFingerprint = previousDesiredFingerprint;
        }
    }
    return result;
}

juce::Result StudioAudioEngine::startRecording(
    const std::vector<RecordingRequest>& requests,
    const RecordingPlan& plan,
    bool captureMidi)
{
    if (renderInProgress.load(std::memory_order_acquire))
        return juce::Result::fail(
            "Wait for the active render to finish before recording.");
    if (const auto result = validateRecordingPlan(plan); result.failed())
        return result;
    auto expectedOperation = 0;
    if (!exclusiveAudioOperation.compare_exchange_strong(
            expectedOperation,
            1,
            std::memory_order_acq_rel))
    {
        return juce::Result::fail(
            expectedOperation == 2
                ? "Wait for plugin state processing to finish before recording."
                : "A recording is already in progress.");
    }
    struct RecordingReservation
    {
        ~RecordingReservation()
        {
            if (!committed)
                operation.store(0, std::memory_order_release);
        }

        std::atomic<int>& operation;
        bool committed = false;
    } reservation { exclusiveAudioOperation };
    if (recordingFinalizing.load(std::memory_order_acquire))
        return juce::Result::fail("The previous recording is still finalizing.");
    if (recordingAccepting.load(std::memory_order_acquire)
        || activeRecorderCount.load(std::memory_order_acquire) > 0)
        return juce::Result::fail("A recording is already in progress.");
    if (requests.empty() && !captureMidi)
        return juce::Result::fail(
            "Arm at least one audio, MIDI, or instrument track before recording.");
    if (requests.size() > maximumRecordingTracks)
        return juce::Result::fail("Too many tracks are armed for one recording pass.");

    if (deviceManager == nullptr
#if defined(STUDIO_DUO_TESTING)
        && !(captureMidi && requests.empty())
#endif
    )
        return juce::Result::fail("No audio device is available.");

    const auto* device = deviceManager != nullptr
        ? deviceManager->getCurrentAudioDevice()
        : nullptr;
    if (!requests.empty()
        && (device == nullptr
            || device->getActiveInputChannels().countNumberOfSetBits() == 0))
        return juce::Result::fail("Enable at least one audio input before recording.");

    const auto activeInputs = device != nullptr
        ? device->getActiveInputChannels()
        : juce::BigInteger {};
    for (std::size_t index = 0; index < requests.size(); ++index)
    {
        const auto& request = requests[index];
        const auto captureChannels = juce::jlimit(1, 2, request.channels);
        if (request.file.getFullPathName().isEmpty())
            return juce::Result::fail("Every armed track needs a recording destination.");
        if (request.firstInputChannel < 0)
            return juce::Result::fail("Recording input channel numbers cannot be negative.");
        for (int channel = 0; channel < captureChannels; ++channel)
        {
            if (!activeInputs[request.firstInputChannel + channel])
            {
                return juce::Result::fail(
                    "An armed track uses an input that is not enabled in audio I/O settings.");
            }
        }

        const auto duplicateDestination = std::any_of(
            requests.cbegin(),
            requests.cbegin() + static_cast<std::ptrdiff_t>(index),
            [&request](const auto& earlier)
            {
                return earlier.file == request.file;
            });
        if (duplicateDestination)
            return juce::Result::fail("Armed tracks must record to separate WAV files.");
    }

    for (std::size_t index = 0; index < requests.size(); ++index)
    {
        auto& recorder = recorders[index];
        if (recorder == nullptr)
            recorder = std::make_unique<LockFreeRecorder>();

        const auto& request = requests[index];
        const auto result = recorder->start(request.file,
                                            currentSampleRate(),
                                            request.channels,
                                            request.firstInputChannel);
        if (result.failed())
        {
            for (std::size_t started = 0; started < index; ++started)
            {
                recorders[started]->stop();
                requests[started].file.deleteFile();
            }
            request.file.deleteFile();
            return juce::Result::fail(
                "Could not start recording track "
                + juce::String(static_cast<int>(index + 1))
                + ": "
                + result.getErrorMessage());
        }
    }

    const auto recordingSampleRate = currentSampleRate();
    if (captureMidi)
    {
        const auto streamStart = streamSampleClock.load(
            std::memory_order_acquire);
        const auto captureStartOffset = static_cast<std::int64_t>(
            std::llround(
                (plan.captureStartSeconds - plan.transportStartSeconds)
                * recordingSampleRate));
        const auto captureEndOffset = plan.captureEndSeconds >= 0.0
            ? static_cast<std::int64_t>(
                  std::llround(
                      (plan.captureEndSeconds
                       - plan.transportStartSeconds)
                      * recordingSampleRate))
            : -1;
        const auto firstOrdinal = midiCapture.writeOrdinal();
        const auto unsupportedAtStart =
            midiCapture.unsupportedEventCount();
        midiRecordingFirstOrdinal.store(
            firstOrdinal,
            std::memory_order_relaxed);
        midiRecordingCompletedOrdinal.store(
            firstOrdinal,
            std::memory_order_relaxed);
        midiRecordingUnsupportedAtStart.store(
            unsupportedAtStart,
            std::memory_order_relaxed);
        midiRecordingCompletedUnsupported.store(
            unsupportedAtStart,
            std::memory_order_relaxed);
        midiRecordingCaptureStartStreamSample.store(
            streamStart + captureStartOffset,
            std::memory_order_relaxed);
        midiRecordingCaptureEndStreamSample.store(
            captureEndOffset >= 0 ? streamStart + captureEndOffset : -1,
            std::memory_order_relaxed);
        midiRecordingTimelineStartSeconds.store(
            plan.captureStartSeconds,
            std::memory_order_relaxed);
        midiRecordingCompletedStreamSample.store(
            streamStart + captureStartOffset,
            std::memory_order_relaxed);
        midiRecordingGeneration.fetch_add(
            1,
            std::memory_order_acq_rel);
        midiRecordingActive.store(true, std::memory_order_release);
    }
    recordingCaptureStartSample.store(
        static_cast<std::int64_t>(std::llround(plan.captureStartSeconds
                                              * recordingSampleRate)),
        std::memory_order_relaxed);
    recordingCaptureEndSample.store(
        plan.captureEndSeconds >= 0.0
            ? static_cast<std::int64_t>(std::llround(plan.captureEndSeconds
                                                    * recordingSampleRate))
            : -1,
        std::memory_order_relaxed);
    recordingTransportEndSample.store(
        plan.transportEndSeconds >= 0.0
            ? static_cast<std::int64_t>(std::llround(plan.transportEndSeconds
                                                    * recordingSampleRate))
            : -1,
        std::memory_order_relaxed);
    recordingLoopEnabled.store(plan.loopEnabled, std::memory_order_relaxed);
    playheadSample.store(
        static_cast<std::int64_t>(std::llround(plan.transportStartSeconds
                                              * recordingSampleRate)),
        std::memory_order_release);
    activeRecorderCount.store(static_cast<int>(requests.size()), std::memory_order_release);
    recordingAccepting.store(true, std::memory_order_release);
    playing.store(true, std::memory_order_release);
    reservation.committed = true;
    return juce::Result::ok();
}

std::vector<StudioAudioEngine::RecordingResult> StudioAudioEngine::stopRecording()
{
    recordingAccepting.store(false, std::memory_order_release);
    playing.store(false, std::memory_order_release);
    softwareMidiGeneration.fetch_add(1, std::memory_order_acq_rel);
    requestMidiNoteTermination();
    waitForRecordingCallbacks();
    return finishRecordingSession();
}

void StudioAudioEngine::stopRecordingAsync(
    std::function<void(std::vector<RecordingResult>)> completion)
{
    if (recordingFinalizing.exchange(true, std::memory_order_acq_rel))
    {
        std::vector<RecordingResult> failure(1);
        failure.front().result = juce::Result::fail("The recording is already finalizing.");
        juce::MessageManager::callAsync(
            [finished = std::move(completion), results = std::move(failure)]() mutable
            {
                if (finished)
                    finished(std::move(results));
            });
        return;
    }

    recordingAccepting.store(false, std::memory_order_release);
    playing.store(false, std::memory_order_release);
    softwareMidiGeneration.fetch_add(1, std::memory_order_acq_rel);
    requestMidiNoteTermination();
    recordingFinalizer.addJob([this, callback = std::move(completion)]() mutable
    {
        waitForRecordingCallbacks();
        auto recordingResults = finishRecordingSession();
        recordingFinalizing.store(false, std::memory_order_release);
        juce::MessageManager::callAsync(
            [finished = std::move(callback), completed = std::move(recordingResults)]() mutable
            {
                if (finished)
                    finished(std::move(completed));
            });
    });
}

StudioAudioEngine::MidiRecordingResult
StudioAudioEngine::stopMidiRecording()
{
    MidiRecordingResult result;
    result.sampleRate = currentSampleRate();
    if (!midiRecordingActive.exchange(false, std::memory_order_acq_rel))
    {
        result.result = juce::Result::fail(
            "No MIDI recording is in progress.");
        return result;
    }
    midiRecordingGeneration.fetch_add(
        1,
        std::memory_order_acq_rel);

    waitForMidiRecordingCallbacks();
    const auto lastOrdinal = midiRecordingCompletedOrdinal.load(
        std::memory_order_acquire);
    const auto firstOrdinal = midiRecordingFirstOrdinal.load(
        std::memory_order_relaxed);
    result.captured = midiCapture.read(firstOrdinal, lastOrdinal);
    const auto unsupportedAtStart =
        midiRecordingUnsupportedAtStart.load(std::memory_order_relaxed);
    const auto unsupportedAtEnd =
        midiRecordingCompletedUnsupported.load(
            std::memory_order_acquire);
    result.captured.unsupportedEvents =
        unsupportedAtEnd >= unsupportedAtStart
        ? unsupportedAtEnd - unsupportedAtStart
        : 0;
    result.captureStartStreamSample =
        midiRecordingCaptureStartStreamSample.load(
            std::memory_order_relaxed);
    const auto captureEnd =
        midiRecordingCompletedStreamSample.load(
            std::memory_order_acquire);
    result.timelineStartSeconds =
        midiRecordingTimelineStartSeconds.load(std::memory_order_relaxed);
    result.durationSeconds = static_cast<double>(
        std::max<std::int64_t>(
            0,
            captureEnd - result.captureStartStreamSample))
        / result.sampleRate;
    if (result.captured.overwrittenEvents > 0)
    {
        result.warning = "MIDI capture overflowed by "
            + juce::String(
                static_cast<juce::int64>(
                    result.captured.overwrittenEvents))
            + " events.";
    }
    if (result.captured.unsupportedEvents > 0)
    {
        if (result.warning.isNotEmpty())
            result.warning << " ";
        result.warning << "Ignored "
                       << juce::String(
                              static_cast<juce::int64>(
                                  result.captured.unsupportedEvents))
                       << " long system-exclusive MIDI events.";
    }
    if (result.durationSeconds <= 0.0)
    {
        result.result = juce::Result::fail(
            "The MIDI recording did not reach its capture range.");
    }
    return result;
}

StudioAudioEngine::MidiRecordingResult
StudioAudioEngine::captureRetrospectiveMidi(
    double durationSeconds,
    const juce::String& targetTrackId) const
{
    MidiRecordingResult result;
    result.sampleRate = currentSampleRate();
    if (!std::isfinite(durationSeconds) || durationSeconds <= 0.0)
    {
        result.result = juce::Result::fail(
            "Retrospective MIDI duration must be positive.");
        return result;
    }
    durationSeconds = juce::jlimit(0.25, 120.0, durationSeconds);
    const auto endStream = streamSampleClock.load(std::memory_order_acquire);
    const auto requestedSamples = static_cast<std::int64_t>(
        std::llround(durationSeconds * result.sampleRate));
    result.captureStartStreamSample = std::max<std::int64_t>(
        0,
        endStream - requestedSamples);
    result.captured = midiCapture.readRecent(
        result.captureStartStreamSample,
        midiCapture.writeOrdinal());
    const auto targetKey = midiInputTrackKey(targetTrackId);
    std::erase_if(result.captured.events, [targetKey](const auto& event)
    {
        return event.targetTrackKey != 0 && event.targetTrackKey != targetKey;
    });
    std::stable_sort(
        result.captured.events.begin(), result.captured.events.end(),
        [](const auto& left, const auto& right)
        {
            return left.streamSample < right.streamSample;
        });
    if (result.captured.events.empty())
    {
        result.result = juce::Result::fail(
            "No recent MIDI input is available for retrospective capture.");
        return result;
    }
    result.captureStartStreamSample =
        result.captured.events.front().streamSample;
    result.durationSeconds = static_cast<double>(
        std::max<std::int64_t>(
            1,
            endStream - result.captureStartStreamSample))
        / result.sampleRate;
    result.timelineStartSeconds = std::max(
        0.0,
        static_cast<double>(
            result.captured.events.front().timelineSample)
            / result.sampleRate);
    if (result.captured.overwrittenEvents > 0)
    {
        result.warning = "The oldest retrospective MIDI events were overwritten.";
    }
    return result;
}

void StudioAudioEngine::waitForRecordingCallbacks() const noexcept
{
    while (recordingCallbacksInFlight.load(std::memory_order_acquire) > 0)
        juce::Thread::sleep(1);
}

void StudioAudioEngine::waitForMidiRecordingCallbacks() const noexcept
{
    while (midiRecordingCallbacksInFlight.load(
               std::memory_order_acquire)
           > 0)
    {
        juce::Thread::sleep(1);
    }
}

std::vector<StudioAudioEngine::RecordingResult> StudioAudioEngine::finishRecordingSession()
{
    const auto count = activeRecorderCount.exchange(0, std::memory_order_acq_rel);
    for (int index = 0; index < count; ++index)
        recorders[static_cast<std::size_t>(index)]->stopAccepting();

    std::vector<RecordingResult> results;
    results.reserve(static_cast<std::size_t>(count));
    for (int index = 0; index < count; ++index)
        results.push_back(recorders[static_cast<std::size_t>(index)]->finishStop());
    exclusiveAudioOperation.store(0, std::memory_order_release);
    resumePendingPluginRuntime();
    return results;
}

std::optional<double> StudioAudioEngine::audioFileDuration(const juce::File& source, juce::String& error)
{
    auto reader = std::unique_ptr<juce::AudioFormatReader>(
        formatManager.createReaderFor(source));
    if (reader == nullptr)
    {
        error = "Studio Duo could not read " + source.getFileName() + ".";
        return std::nullopt;
    }

    return static_cast<double>(reader->lengthInSamples) / reader->sampleRate;
}

std::vector<double> StudioAudioEngine::analyseTransients(const AudioClip& clip,
                                                         juce::String& error)
{
    auto audio = readAndResample(clip.sourceFile, currentSampleRate(), error);
    if (!audio.has_value())
        return {};

    auto transients = AudioAnalysis::detectTransients(*audio,
                                                      currentSampleRate());
    transients.erase(
        std::remove_if(transients.begin(),
                       transients.end(),
                       [&clip](double transient)
                       {
                           return transient < clip.sourceRangeStartSeconds
                               || transient > clip.sourceRangeEnd();
                       }),
        transients.end());
    return transients;
}

juce::Result StudioAudioEngine::renderClipToWav(const AudioClip& clip,
                                                const juce::File& destination,
                                                double renderSampleRate)
{
    juce::String error;
    auto audio = readAndResample(clip.sourceFile, renderSampleRate, error);
    if (!audio.has_value())
        return juce::Result::fail(error);
    auto processed = processClipAudio(clip,
                                      *audio,
                                      renderSampleRate,
                                      error);
    if (!processed.has_value())
        return juce::Result::fail(error);
    if (!destination.getParentDirectory().createDirectory())
        return juce::Result::fail("Could not create the consolidation directory.");
    if (destination.existsAsFile() && !destination.deleteFile())
        return juce::Result::fail("Could not replace the consolidated audio file.");

    std::unique_ptr<juce::OutputStream> stream = destination.createOutputStream();
    if (stream == nullptr)
        return juce::Result::fail("Could not open the consolidated audio file.");
    juce::WavAudioFormat wav;
    auto writer = wav.createWriterFor(stream,
                                      writerOptions(renderSampleRate, 2));
    if (writer == nullptr)
        return juce::Result::fail("Could not create the consolidated WAV writer.");

    RenderClip renderClip;
    renderClip.lengthSamples = static_cast<std::int64_t>(
        std::llround(clip.durationSeconds * renderSampleRate));
    renderClip.sampleRate = renderSampleRate;
    renderClip.gain = juce::Decibels::decibelsToGain(clip.gainDecibels);
    renderClip.processing = clip;
    renderClip.processing.sourceOffsetSeconds = 0.0;
    renderClip.processing.sourceLengthSeconds = clip.durationSeconds;
    renderClip.processing.sourceRangeStartSeconds = 0.0;
    renderClip.processing.sourceRangeEndSeconds = clip.durationSeconds;
    renderClip.processing.playbackRate = 1.0;
    renderClip.processing.reversed = false;
    renderClip.processing.warpMarkers.clear();
    renderClip.samples = std::make_shared<const juce::AudioBuffer<float>>(std::move(*processed));

    juce::AudioBuffer<float> block(2, 2048);
    std::int64_t position = 0;
    while (position < renderClip.lengthSamples)
    {
        const auto samples = static_cast<int>(std::min<std::int64_t>(
            block.getNumSamples(),
            renderClip.lengthSamples - position));
        block.clear();
        for (int sample = 0; sample < samples; ++sample)
        {
            float left = 0.0f;
            float right = 0.0f;
            readRenderClipSample(renderClip,
                                 position + sample,
                                 left,
                                 right);
            block.setSample(0, sample, juce::jlimit(-1.0f, 1.0f, left));
            block.setSample(1, sample, juce::jlimit(-1.0f, 1.0f, right));
        }
        if (!writer->writeFromAudioSampleBuffer(block, 0, samples))
            return juce::Result::fail("Consolidation stopped while writing audio.");
        position += samples;
    }
    writer->flush();
    return juce::Result::ok();
}

juce::Result StudioAudioEngine::startLatencyCalibration(int outputChannel,
                                                        int inputChannel)
{
    if (recordingAccepting.load(std::memory_order_acquire)
        || recordingFinalizing.load(std::memory_order_acquire))
        return juce::Result::fail("Stop recording before calibrating hardware latency.");
    if (calibrationActive.load(std::memory_order_acquire))
        return juce::Result::fail("A hardware latency calibration is already running.");
    if (deviceManager == nullptr)
        return juce::Result::fail("No audio device is available.");
    if (outputChannel < 0 || inputChannel < 0)
        return juce::Result::fail("Calibration channel numbers cannot be negative.");

    auto* device = deviceManager->getCurrentAudioDevice();
    if (device == nullptr
        || !device->getActiveOutputChannels()[outputChannel]
        || !device->getActiveInputChannels()[inputChannel])
    {
        return juce::Result::fail(
            "Enable the selected reamp output and return input in audio I/O settings.");
    }

    playing.store(false, std::memory_order_release);
    calibrationOutputChannel.store(outputChannel, std::memory_order_relaxed);
    calibrationInputChannel.store(inputChannel, std::memory_order_relaxed);
    calibrationSamplesElapsed.store(0, std::memory_order_relaxed);
    calibrationLatencySamples.store(-1, std::memory_order_relaxed);
    calibrationResultReady.store(false, std::memory_order_release);
    calibrationActive.store(true, std::memory_order_release);
    return juce::Result::ok();
}

std::optional<StudioAudioEngine::LatencyCalibrationResult>
StudioAudioEngine::takeLatencyCalibrationResult()
{
    if (!calibrationResultReady.exchange(false, std::memory_order_acq_rel))
        return std::nullopt;

    LatencyCalibrationResult result;
    result.latencySamples = calibrationLatencySamples.load(
        std::memory_order_acquire);
    if (result.latencySamples < 0)
        result.result = juce::Result::fail(
            "No calibration return pulse was detected within two seconds.");
    return result;
}

juce::Result StudioAudioEngine::renderToWav(const Project& project,
                                            const juce::File& destination,
                                            double renderSampleRate,
                                            std::vector<PluginRuntimeRequest> pluginRequests)
{
    juce::AudioBuffer<float> rendered;
    if (const auto result = renderToBuffer(
            project,
            rendered,
            renderSampleRate,
            std::move(pluginRequests));
        result.failed())
        return result;

    if (!destination.getParentDirectory().createDirectory())
        return juce::Result::fail("Could not create the export directory.");
    if (destination.existsAsFile() && !destination.deleteFile())
        return juce::Result::fail("Could not replace the existing export.");

    std::unique_ptr<juce::OutputStream> stream = destination.createOutputStream();
    if (stream == nullptr)
        return juce::Result::fail("Could not open the export file.");

    juce::WavAudioFormat wav;
    auto writer = wav.createWriterFor(stream, writerOptions(renderSampleRate, 2));
    if (writer == nullptr)
        return juce::Result::fail("Could not create the WAV export writer.");

    if (!writer->writeFromAudioSampleBuffer(
            rendered,
            0,
            rendered.getNumSamples()))
        return juce::Result::fail(
            "The WAV export stopped while writing audio.");

    writer->flush();
    return juce::Result::ok();
}

juce::Result StudioAudioEngine::renderRangeToBuffer(
    const Project& project,
    juce::AudioBuffer<float>& destination,
    double renderSampleRate,
    const RenderRange& range,
    std::vector<PluginRuntimeRequest> pluginRequests)
{
    return renderToBufferInternal(
        project, destination, renderSampleRate,
        std::move(pluginRequests), range);
}

juce::Result StudioAudioEngine::renderToBuffer(
    const Project& project,
    juce::AudioBuffer<float>& destination,
    double renderSampleRate,
    std::vector<PluginRuntimeRequest> pluginRequests)
{
    return renderToBufferInternal(
        project, destination, renderSampleRate,
        std::move(pluginRequests), std::nullopt);
}

std::optional<juce::Range<std::int64_t>> StudioAudioEngine::prepareRenderRange(
    RenderSnapshot& snapshot,
    const RenderRange& range,
    juce::String& error)
{
    const auto start = static_cast<std::int64_t>(
        std::llround(range.startSeconds * snapshot.sampleRate));
    const auto end = static_cast<std::int64_t>(
        std::llround(range.endSeconds * snapshot.sampleRate));
    const auto latency = snapshot.clickCompensation.delaySamples;
    const auto tail = range.tailSeconds.has_value()
        ? static_cast<std::int64_t>(
            std::llround(*range.tailSeconds * snapshot.sampleRate))
        : std::max<std::int64_t>(
            0, snapshot.lengthSamples - snapshot.contentLengthSamples - latency);
    if (end <= start || end + latency + tail > std::numeric_limits<int>::max())
    {
        error = "The export range is empty at this sample rate or too long for a memory buffer.";
        return std::nullopt;
    }

    snapshot.loopEnabled = false;
    snapshot.contentLengthSamples = end;
    snapshot.lengthSamples = end + latency + tail;
    for (auto& track : snapshot.tracks)
        for (auto& source : track.sources)
            for (auto& clip : source.clips)
                clip.lengthSamples = std::max<std::int64_t>(
                    0, std::min(clip.lengthSamples, end - clip.startSample));

    for (auto& track : snapshot.midiTracks)
    {
        RenderSnapshot::MidiTrack history;
        for (const auto& event : track.events)
        {
            if (event.sample >= end)
                break;
            trackActiveMidiMessage(
                history,
                juce::MidiMessage(event.data.data(), static_cast<int>(event.size), 0.0));
        }
        track.events.erase(
            std::lower_bound(
                track.events.begin(), track.events.end(), end,
                [](const auto& event, std::int64_t position) { return event.sample < position; }),
            track.events.end());
        const auto append = [&track, end](const juce::MidiMessage& message)
        {
            RenderSnapshot::MidiTrack::Event event;
            event.sample = end;
            event.size = static_cast<std::uint8_t>(message.getRawDataSize());
            std::copy_n(message.getRawData(), event.size, event.data.begin());
            track.events.push_back(event);
        };
        for (int channel = 1; channel <= 16; ++channel)
        {
            const auto channelIndex = static_cast<std::size_t>(channel - 1);
            auto activeChannel = history.activeScheduledState->sustainDown[channelIndex];
            for (int note = 0; note < 128; ++note)
            {
                if (history.activeScheduledState->notes[
                        channelIndex * 128 + static_cast<std::size_t>(note)] == 0)
                    continue;
                append(juce::MidiMessage::noteOff(channel, note));
                activeChannel = true;
            }
            if (activeChannel)
            {
                // Release notes, not all-sound-off, so instrument tails can decay.
                append(juce::MidiMessage::controllerEvent(channel, 64, 0));
                append(juce::MidiMessage::allNotesOff(channel));
            }
        }
    }
    return juce::Range<std::int64_t>(start + latency, snapshot.lengthSamples);
}

juce::Result StudioAudioEngine::renderToBufferInternal(
    const Project& project,
    juce::AudioBuffer<float>& destination,
    double renderSampleRate,
    std::vector<PluginRuntimeRequest> pluginRequests,
    std::optional<RenderRange> range)
{
    if (!std::isfinite(renderSampleRate) || renderSampleRate <= 0.0)
        return juce::Result::fail("Render sample rate must be finite and positive.");
    if (range.has_value()
        && (!std::isfinite(range->startSeconds)
            || !std::isfinite(range->endSeconds)
            || range->startSeconds < 0.0
            || range->endSeconds <= range->startSeconds
            || (range->tailSeconds.has_value()
                && (!std::isfinite(*range->tailSeconds) || *range->tailSeconds < 0.0))
            || (range->endSeconds + range->tailSeconds.value_or(0.0)) * renderSampleRate
                > static_cast<double>(std::numeric_limits<int>::max())))
        return juce::Result::fail("The export range or effects tail is invalid or too long to render.");
    auto expectedRender = false;
    if (!renderInProgress.compare_exchange_strong(
            expectedRender,
            true,
            std::memory_order_acq_rel))
        return juce::Result::fail("Another render is already running.");
    struct RenderScope
    {
        ~RenderScope()
        {
            active.store(false, std::memory_order_release);
        }

        std::atomic<bool>& active;
    } renderScope { renderInProgress };
    if (project.hasActivePluginInserts() && pluginRequests.empty())
        return juce::Result::fail(
            "Buffer rendering cannot omit active plugins.");

    prepareRackRequests(project, pluginRequests);
    if (!pluginRequests.empty())
    {
        if (isRecording()
            || recordingFinalizing.load(std::memory_order_acquire))
            return juce::Result::fail(
                "Stop and finalize recording before rendering.");

        auto callbackSuspended = false;
        if (deviceManager != nullptr)
        {
            deviceManager->removeAudioCallback(this);
            callbackSuspended = true;
            for (int attempt = 0;
                 attempt < 1000
                 && audioCallbacksInFlight.load(
                        std::memory_order_acquire)
                     > 0;
                 ++attempt)
                juce::Thread::sleep(1);
            if (audioCallbacksInFlight.load(
                    std::memory_order_acquire) > 0)
            {
                deviceManager->addAudioCallback(this);
                return juce::Result::fail(
                    "Audio callback did not stop before rendering.");
            }
        }

        auto renderProject = project;
        renderProject.metronomeEnabled = false;
        if (range.has_value())
            renderProject.loopEnabled = false;
        for (auto& route : renderProject.routingConnections)
            if (route.kind == RouteKind::controlRoom)
                route.enabled = false;

        const auto previousSampleRate = sampleRate.load(
            std::memory_order_acquire);
        const auto previousBlockSize = deviceBlockSize.load(
            std::memory_order_acquire);
        const auto previousMetronome = metronomeEnabled.load(
            std::memory_order_acquire);
        sampleRate.store(renderSampleRate, std::memory_order_release);
        constexpr auto renderBlockSize = 512;
        deviceBlockSize.store(renderBlockSize, std::memory_order_release);
        metronomeEnabled.store(false, std::memory_order_release);
        playing.store(false, std::memory_order_release);
        playheadSample.store(0, std::memory_order_release);

        const auto restoreSettings = [&](bool reloadLiveProject)
            -> juce::Result
        {
            playing.store(false, std::memory_order_release);
            sampleRate.store(previousSampleRate, std::memory_order_release);
            deviceBlockSize.store(previousBlockSize,
                                  std::memory_order_release);
            metronomeEnabled.store(previousMetronome,
                                   std::memory_order_release);
            auto restoration = juce::Result::ok();
            if (reloadLiveProject)
            {
                if (const auto result = forcePluginRuntimeReloadInternal(
                        project,
                        pluginRequests,
                        {},
                        true);
                    result.failed())
                {
                    restoration = juce::Result::fail(
                        "Could not restore the live project: "
                        + result.getErrorMessage());
                }
                else
                {
                    if (!waitForPluginRuntimeTransition(10000))
                    {
                        restoration = juce::Result::fail(
                            "Timed out while restoring the live project.");
                    }
                }
                metronomeEnabled.store(previousMetronome,
                                       std::memory_order_release);
            }
            if (callbackSuspended && deviceManager != nullptr)
                deviceManager->addAudioCallback(this);
            return restoration;
        };
        const auto restoreAfterFailure = [&](const juce::Result& failure,
                                             bool reloadLiveProject)
        {
            if (const auto restore = restoreSettings(reloadLiveProject);
                restore.failed())
            {
                return juce::Result::fail(
                    failure.getErrorMessage()
                    + " Live audio restoration failed: "
                    + restore.getErrorMessage());
            }
            return failure;
        };

        auto renderRequests = pluginRequests;
        for (auto& request : renderRequests)
            request.nonRealtime = true;
        if (const auto result = updateProjectInternal(
                renderProject,
                renderRequests,
                true);
            result.failed())
        {
            return restoreAfterFailure(result, false);
        }
        if (!waitForPluginRuntimeTransition(10000))
        {
            return restoreAfterFailure(
                juce::Result::fail(
                    "Timed out while preparing processors for rendering."),
                true);
        }
        const auto renderStatuses = pluginRuntimeStatuses();
        for (const auto& status : renderStatuses)
        {
            if (status.state == PluginRuntimeStatus::State::failed
                || status.state == PluginRuntimeStatus::State::missing)
            {
                return restoreAfterFailure(
                    juce::Result::fail(
                        status.name + ": " + status.message),
                    true);
            }
        }
        if (!waitForPluginRuntimeTransition(10000))
        {
            return restoreAfterFailure(
                    juce::Result::fail(
                        "Timed out while refreshing processor timing for rendering."),
                    true);
        }

        const auto snapshotIndex = activeSnapshot.load(
            std::memory_order_acquire);
        auto& snapshot = snapshots[static_cast<std::size_t>(snapshotIndex)];
        juce::Range<std::int64_t> window(0, snapshot.lengthSamples);
        if (range.has_value())
        {
            juce::String error;
            const auto resolved = prepareRenderRange(snapshot, *range, error);
            if (!resolved.has_value())
                return restoreAfterFailure(juce::Result::fail(error), true);
            window = *resolved;
        }
        const auto length = window.getLength();
        if (length <= 0
            || length
                > static_cast<std::int64_t>(
                    std::numeric_limits<int>::max()))
        {
            return restoreAfterFailure(
                juce::Result::fail(
                    "Rendered project is too long for a memory buffer."),
                true);
        }
        juce::String bufferError;
        if (!boundedAudioSampleCount(static_cast<double>(length), 2, bufferError))
            return restoreAfterFailure(juce::Result::fail(bufferError), true);
        destination.setSize(
            2,
            static_cast<int>(length),
            false,
            true,
            false);
        destination.clear();

        const auto hasSandboxedProcessors = std::any_of(
            pluginRequests.cbegin(),
            pluginRequests.cend(),
            [](const auto& request)
            {
                return !request.bypassed
                    && !request.missing
                    && request.deviceIdentifier.isEmpty()
                    && request.bridgeMode == PluginBridgeMode::sandboxed;
            });
        juce::AudioBuffer<float> block(2, renderBlockSize);
        juce::AudioIODeviceCallbackContext context;
        playing.store(true, std::memory_order_release);
        auto offset = std::int64_t { 0 };
        // Offline float stems bypass only this thread's hardware-output clamp.
        const juce::ScopedValueSetter<bool> offlineCallbackScope(offlineRenderCallback, true);
        while (offset < window.getEnd())
        {
            const auto samples = static_cast<int>(std::min<std::int64_t>(
                renderBlockSize, window.getEnd() - offset));
            block.clear();
            float* outputs[] {
                block.getWritePointer(0),
                block.getWritePointer(1)
            };
            audioDeviceIOCallbackWithContext(
                nullptr,
                0,
                outputs,
                2,
                samples,
                context);
            const auto capturedStart = std::max(offset, window.getStart());
            const auto capturedSamples = static_cast<int>(
                std::max<std::int64_t>(0, offset + samples - capturedStart));
            if (capturedSamples > 0)
            {
                const auto destinationOffset = static_cast<int>(capturedStart - window.getStart());
                const auto sourceOffset = static_cast<int>(capturedStart - offset);
                for (int channel = 0; channel < 2; ++channel)
                    destination.copyFrom(
                        channel, destinationOffset, block, channel, sourceOffset, capturedSamples);
            }
            offset += samples;
            const auto runtimeIndex = activePluginRuntime.load(std::memory_order_acquire);
            for (const auto& track : pluginRuntimeGraphs[static_cast<std::size_t>(runtimeIndex)].tracks)
            {
                for (const auto& insert : track.inserts)
                {
                    if (hasSandboxedProcessors && insert.bridge != nullptr)
                        if (const auto completed = insert.bridge->waitForPendingOutput(std::chrono::seconds(5));
                            completed.failed())
                            return restoreAfterFailure(juce::Result::fail(
                                insert.name + ": " + completed.getErrorMessage()), true);
                    if (const auto* clap = dynamic_cast<const ClapPluginInstance*>(insert.inProcess.get());
                        clap != nullptr && clap->suppressedProcessBlockCount() != 0)
                        return restoreAfterFailure(juce::Result::fail(
                            insert.name + ": CLAP processing was suppressed or failed during offline export."), true);
                }
            }
        }
        for (const auto& status : pluginRuntimeStatuses())
            if (status.state == PluginRuntimeStatus::State::failed
                || status.state == PluginRuntimeStatus::State::missing)
                return restoreAfterFailure(
                    juce::Result::fail(status.name + ": " + status.message), true);
        if (const auto restore = restoreSettings(true); restore.failed())
            return juce::Result::fail(
                "Render completed, but live audio restoration failed: "
                + restore.getErrorMessage());
        return juce::Result::ok();
    }

    juce::String error;
    auto snapshot = buildSnapshot(project, renderSampleRate, {}, error);
    if (!snapshot.has_value())
        return juce::Result::fail(error);
    juce::Range<std::int64_t> window(0, snapshot->lengthSamples);
    if (range.has_value())
    {
        const auto resolved = prepareRenderRange(*snapshot, *range, error);
        if (!resolved.has_value())
            return juce::Result::fail(error);
        window = *resolved;
    }
    if (window.getLength() <= 0
        || window.getLength()
            > static_cast<std::int64_t>(std::numeric_limits<int>::max()))
        return juce::Result::fail("Rendered project is too long for a memory buffer.");
    if (!boundedAudioSampleCount(static_cast<double>(window.getLength()), 2, error))
        return juce::Result::fail(error);

    destination.setSize(
        2,
        static_cast<int>(window.getLength()),
        false,
        true,
        false);
    destination.clear();
    for (int sample = 0; sample < destination.getNumSamples(); ++sample)
    {
        float left = 0.0f;
        float right = 0.0f;
        const auto position = window.getStart() + sample;
        const auto timelineSample = snapshot->loopEnabled
            ? wrapLoopPosition(position,
                               snapshot->loopStartSample,
                               snapshot->loopEndSample)
            : position;
        mixSample(*snapshot, timelineSample, left, right);
        destination.setSample(0, sample, left);
        destination.setSample(1, sample, right);
    }
    return juce::Result::ok();
}

std::optional<StudioAudioEngine::RenderSnapshot> StudioAudioEngine::buildSnapshot(
    const Project& project,
    double targetSampleRate,
    const std::vector<PluginRuntimeRequest>& pluginRequests,
    juce::String& error)
{
    if (!project.validateTransport(error))
        return std::nullopt;
    if (const auto loopValidation = TransportEditing::validateLoopRange(
            { project.loopEnabled, project.loopStartSeconds, project.loopEndSeconds },
            targetSampleRate);
        loopValidation.failed())
    {
        error = loopValidation.getErrorMessage();
        return std::nullopt;
    }
    const auto contentSamples = std::ceil(project.lengthSeconds() * targetSampleRate);
    if (!std::isfinite(contentSamples)
        || contentSamples > std::nextafter(
            static_cast<double>(std::numeric_limits<std::int64_t>::max()), 0.0))
    {
        error = "The project exceeds the supported audio sample clock.";
        return std::nullopt;
    }
    RenderSnapshot snapshot;
    snapshot.sampleRate = targetSampleRate;
    snapshot.processingQuantum = juce::jlimit(
        1,
        PluginBridgeSharedState::maxBlockSize,
        deviceBlockSize.load(std::memory_order_acquire));
    snapshot.contentLengthSamples = static_cast<std::int64_t>(contentSamples);
    snapshot.lengthSamples = snapshot.contentLengthSamples;
    snapshot.loopStartSample = std::llround(project.loopStartSeconds * targetSampleRate);
    snapshot.loopEndSample = std::llround(project.loopEndSeconds * targetSampleRate);
    snapshot.tempo = project.tempo;
    for (const auto& change : project.tempoChanges)
        snapshot.tempoChanges.push_back({ change.timeSeconds, change.bpm, change.rampToNext });
    for (const auto& change : project.meterChanges)
        snapshot.meterChanges.push_back({ change.timeSeconds, change.numerator, change.denominator });
    snapshot.timeSignatureNumerator = project.timeSignatureNumerator;
    snapshot.timeSignatureDenominator = project.timeSignatureDenominator;
    snapshot.metronomeSubdivision = project.metronomeSubdivision;
    snapshot.metronomeOutputChannel = project.metronomeOutputChannel;
    snapshot.metronomeLevel = project.metronomeLevel;
    snapshot.metronomeAccentLevel = project.metronomeAccentLevel;
    snapshot.clickChanges.push_back({
        0.0, true, project.metronomeSubdivision,
        project.metronomeLevel, project.metronomeAccentLevel, 1
    });
    for (const auto& section : project.sections)
    {
        if (!section.clickSettings.has_value())
            continue;
        const auto& settings = *section.clickSettings;
        auto accents = std::uint32_t { 0 };
        for (const auto beat : settings.accentBeats)
            accents |= std::uint32_t { 1 } << static_cast<unsigned int>(beat - 1);
        snapshot.clickChanges.push_back({
            section.timeSeconds, settings.enabled, settings.subdivision,
            settings.level, settings.accentLevel, accents
        });
    }
    std::stable_sort(
        snapshot.clickChanges.begin(), snapshot.clickChanges.end(),
        [](const auto& left, const auto& right) { return left.timeSeconds < right.timeSeconds; });
    snapshot.loopEnabled = project.loopEnabled && snapshot.loopEndSample > snapshot.loopStartSample;
    for (const auto& route : project.reampRoutes)
    {
        if (route.enabled && route.type == TonePathType::hardware)
        {
            snapshot.hardwareSends.push_back({
                runtimeKey(route.sourceTrackId),
                route.outputChannel
            });
        }
    }

    const auto compiledRouting = RoutingGraphCompiler::compile(project, error);
    if (!compiledRouting.has_value())
        return std::nullopt;
    {
        const juce::ScopedLock lock(meterLock);
        for (auto& meter : meterSlots)
            if (meter.trackId.isNotEmpty() && project.findTrack(meter.trackId) == nullptr)
            {
                meter.runtimeKey.store(0, std::memory_order_release);
                meter.trackId.clear();
                meter.preFaderLeft.store(0.0f, std::memory_order_relaxed);
                meter.preFaderRight.store(0.0f, std::memory_order_relaxed);
                meter.postFaderLeft.store(0.0f, std::memory_order_relaxed);
                meter.postFaderRight.store(0.0f, std::memory_order_relaxed);
            }
    }
    std::vector<juce::String> routingOrder;
    routingOrder.reserve(compiledRouting->tracks.size());
    for (const auto& track : compiledRouting->tracks)
        routingOrder.push_back(track.id);
    const auto masterId = project.masterTrackId();

    if (const auto master = std::find_if(project.tracks.cbegin(), project.tracks.cend(), [](const auto& track)
        {
            return track.type == TrackType::master;
        }); master != project.tracks.cend())
    {
        snapshot.masterRuntimeKey = runtimeKey(master->id);
        snapshot.masterGain = juce::Decibels::decibelsToGain(master->volumeDecibels);
        snapshot.masterPan = master->pan;
        snapshot.masterAudible = !master->muted;
        snapshot.masterPolarityInverted =
            master->polarityInverted;
    }

    constexpr std::size_t maximumDecodedCacheBytes = 64 * 1024 * 1024;
    std::size_t decodedCacheBytes = 0;
    std::map<juce::String, juce::AudioBuffer<float>> decodedSources;
    juce::String largeSourcePath;
    std::optional<juce::AudioBuffer<float>> largeSource;
    std::map<juce::String, MediaFileRevision> sourceRevisions;
    std::map<juce::String, std::shared_ptr<const juce::AudioBuffer<float>>> preparedForBuild;
    std::size_t preparedBytes = 0;
    {
        const juce::ScopedLock lock(preparedClipCacheLock);
        std::erase_if(preparedClipCache, [](const auto& entry) { return entry.second.expired(); });
    }
    const auto buildClips = [this, &project, targetSampleRate, &error, &decodedSources, &decodedCacheBytes,
                            &largeSource, &largeSourcePath, &sourceRevisions, &preparedForBuild, &preparedBytes](
                                const Track& track,
                                const std::vector<CompRegion>* compRegions,
                                bool referencedContent = false)
        -> std::optional<std::vector<RenderClip>>
    {
        std::vector<RenderClip> clips;
        if (!referencedContent && !project.isTrackActive(track.id))
            return clips;
        clips.reserve(track.clips.size());
        for (const auto& clip : track.clips)
        {
            if (clip.muted || !clip.sourceFile.existsAsFile())
                continue;

            const auto sourcePath = clip.sourceFile.getFullPathName();
            auto revision = sourceRevisions.find(sourcePath);
            if (revision == sourceRevisions.end())
            {
                const auto observed = readMediaFileRevision(clip.sourceFile, error);
                if (!observed)
                    return std::nullopt;
                revision = sourceRevisions.emplace(sourcePath, *observed).first;
            }
            const auto key = preparedClipKey(clip, targetSampleRate, revision->second);
            if (!preparedForBuild.contains(key))
            {
                const auto count = boundedAudioSampleCount(clip.durationSeconds * targetSampleRate, 2, error);
                if (!count || !reservePreparedAudio(static_cast<std::size_t>(*count) * 2 * sizeof(float),
                                                     preparedBytes, error))
                    return std::nullopt;
            }
            std::shared_ptr<const juce::AudioBuffer<float>> prepared;
            if (const auto existing = preparedForBuild.find(key); existing != preparedForBuild.end())
                prepared = existing->second;
            else if (revision->second.reusable)
            {
                const juce::ScopedLock lock(preparedClipCacheLock);
                if (const auto cachedPrepared = preparedClipCache.find(key); cachedPrepared != preparedClipCache.end())
                    prepared = cachedPrepared->second.lock();
            }
            if (prepared == nullptr)
            {
                auto cached = decodedSources.find(sourcePath);
                const juce::AudioBuffer<float>* audio = nullptr;
                if (cached != decodedSources.end())
                    audio = &cached->second;
                else if (largeSource && largeSourcePath == sourcePath)
                    audio = &*largeSource;
                else
                {
                    auto decoded = readAndResample(clip.sourceFile, targetSampleRate, error);
                    if (!decoded)
                        return std::nullopt;
                    const auto bytes = static_cast<std::size_t>(decoded->getNumChannels())
                        * static_cast<std::size_t>(decoded->getNumSamples()) * sizeof(float);
                    if (bytes <= maximumDecodedCacheBytes - decodedCacheBytes)
                    {
                        decodedCacheBytes += bytes;
                        cached = decodedSources.emplace(sourcePath, std::move(*decoded)).first;
                        audio = &cached->second;
                    }
                    else
                    {
                        largeSource = std::move(*decoded);
                        largeSourcePath = sourcePath;
                        audio = &*largeSource;
                    }
                }
                auto processed = processClipAudio(clip, *audio, targetSampleRate, error);
                if (!processed)
                    return std::nullopt;
                prepared = std::make_shared<const juce::AudioBuffer<float>>(std::move(*processed));
                if (revision->second.reusable)
                {
                    const juce::ScopedLock lock(preparedClipCacheLock);
                    preparedClipCache[key] = prepared;
                }
            }
            preparedForBuild.emplace(key, prepared);
            auto preparedClip = clip;
            preparedClip.sourceOffsetSeconds = 0.0;
            preparedClip.sourceLengthSeconds = clip.durationSeconds;
            preparedClip.sourceRangeStartSeconds = 0.0;
            preparedClip.sourceRangeEndSeconds = clip.durationSeconds;
            preparedClip.playbackRate = 1.0;
            preparedClip.reversed = false;
            preparedClip.warpMarkers.clear();

            const auto addRange = [&](double rangeStart, double rangeEnd)
            {
                const auto intersectionStart = std::max(clip.startSeconds, rangeStart);
                const auto intersectionEnd = std::min(clip.endSeconds(), rangeEnd);
                if (intersectionEnd <= intersectionStart)
                    return;

                RenderClip renderClip;
                renderClip.startSample = static_cast<std::int64_t>(
                    std::llround(intersectionStart * targetSampleRate));
                renderClip.lengthSamples = static_cast<std::int64_t>(
                    std::llround((intersectionEnd - intersectionStart)
                                 * targetSampleRate));
                renderClip.timelineOffsetBaseSeconds = intersectionStart
                    - clip.startSeconds;
                renderClip.sampleRate = targetSampleRate;
                renderClip.gain = juce::Decibels::decibelsToGain(clip.gainDecibels);
                renderClip.processing = preparedClip;
                renderClip.samples = prepared;
                if (renderClip.lengthSamples > 0)
                    clips.push_back(std::move(renderClip));
            };

            if (compRegions == nullptr)
            {
                addRange(clip.startSeconds, clip.endSeconds());
            }
            else
            {
                for (const auto& region : *compRegions)
                    if (region.sourceTrackId == track.id)
                        addRange(region.startSeconds, region.endSeconds());
            }
        }

        return clips;
    };

    for (const auto& trackId : routingOrder)
    {
        const auto* parentPointer = project.findTrack(trackId);
        if (parentPointer == nullptr)
        {
            error = "A routed track became unavailable.";
            return std::nullopt;
        }
        const auto& parent = *parentPointer;
        const auto* compiledTrack = compiledRouting->findTrack(parent.id);
        if (compiledTrack == nullptr)
        {
            error = "A compiled routing track became unavailable.";
            return std::nullopt;
        }
        const auto wholeContentSoloActive = compiledTrack->processing;
        const auto trackSoloActive = compiledTrack->audible;
        const auto* linkedRoute = project.reampRouteForReturn(parent.id);
        const auto* contentParent =
            linkedRoute != nullptr
                && linkedRoute->enabled
                && linkedRoute->type == TonePathType::plugin
            ? project.findTrack(linkedRoute->sourceTrackId)
            : &parent;
        if (contentParent == nullptr)
        {
            error = "A plugin tone path source became unavailable.";
            return std::nullopt;
        }
        const auto referencesReampSource = contentParent != &parent;

        RenderTrack renderTrack;
        renderTrack.runtimeKey = runtimeKey(parent.id);
        renderTrack.volumeGain = juce::Decibels::decibelsToGain(parent.volumeDecibels);
        renderTrack.vcaGain = compiledTrack->vcaGain;
        renderTrack.pan = parent.pan;
        renderTrack.polarityInverted = compiledTrack->polarityInverted;
        renderTrack.audible = project.isTrackActive(parent.id) && !parent.muted && trackSoloActive;
        renderTrack.processing = project.isTrackActive(parent.id) && !parent.muted && wholeContentSoloActive;
        renderTrack.inputMonitoring =
            parent.type == TrackType::audio
            && parent.inputMonitoring && project.isTrackActive(parent.id);
        renderTrack.inputMetering =
            parent.type == TrackType::audio
            && (parent.inputMonitoring || parent.armed)
            && project.isTrackActive(parent.id);
        renderTrack.inputChannel = parent.inputChannel;
        renderTrack.inputChannels = parent.stereoInput ? 2 : 1;
        renderTrack.meterIndex = meterSlotFor(parent.id);
        const auto anySoloedChild = std::any_of(
            project.tracks.cbegin(),
            project.tracks.cend(),
            [contentParent](const auto& child)
            {
                return child.parentTrackId == contentParent->id
                    && child.solo;
            });

        auto parentClips = buildClips(*contentParent, nullptr, referencesReampSource && project.isTrackActive(parent.id));
        if (!parentClips.has_value())
            return std::nullopt;

        RenderSource parentSource;
        parentSource.trackId = contentParent->id;
        parentSource.isParentContent = true;
        parentSource.audible = renderTrack.processing
            && !anySoloedChild;
        parentSource.clips = std::move(*parentClips);
        renderTrack.sources.push_back(std::move(parentSource));

        const auto activeTakeId = project.activeTakeTrackId(
            contentParent->id);
        for (const auto& child : project.tracks)
        {
            if (child.parentTrackId != contentParent->id)
                continue;

            const auto selectedByComp = std::any_of(
                contentParent->compRegions.cbegin(),
                contentParent->compRegions.cend(),
                [&child](const auto& region)
                {
                    return region.sourceTrackId == child.id;
                });
            const auto selectedByPlaylist =
                contentParent->compRegions.empty()
                && child.id == activeTakeId;
            const auto selectedBySolo = child.solo;
            const auto selectedByExpanded =
                !contentParent->versionsCollapsed;
            if (!selectedByExpanded
                && !selectedByComp
                && !selectedByPlaylist
                && !selectedBySolo)
                continue;

            auto childClips = buildClips(
                child,
                !selectedByExpanded
                        && selectedByComp
                        && !selectedBySolo
                    ? &contentParent->compRegions
                    : nullptr,
                referencesReampSource && project.isTrackActive(parent.id) && child.active);
            if (!childClips.has_value())
                return std::nullopt;

            RenderSource source;
            source.runtimeKey = referencesReampSource
                ? 0
                : runtimeKey(child.id);
            source.trackId = child.id;
            source.isParentContent = referencesReampSource;
            source.volumeGain = juce::Decibels::decibelsToGain(child.volumeDecibels);
            source.pan = child.pan;
            source.audible = (referencesReampSource ? child.active : project.isTrackActive(child.id)) && !parent.muted
                && !child.muted
                && (anySoloedChild
                        ? child.solo
                        : wholeContentSoloActive || child.solo);
            source.clips = std::move(*childClips);
            renderTrack.sources.push_back(std::move(source));
        }

        snapshot.tracks.push_back(std::move(renderTrack));
    }

    const auto midiOrder = RoutingGraph::midiOrder(project, error);
    if (!midiOrder.has_value())
        return std::nullopt;
    const auto compileMidiEvents =
        [&project, targetSampleRate](
            const Track& track,
            RenderSnapshot::MidiTrack& destination)
    {
        if (!project.isTrackActive(track.id))
            return;
        const auto append = [&destination](
                                std::int64_t sample,
                                const juce::MidiMessage& message,
                                std::uint8_t priority)
        {
            const auto size = message.getRawDataSize();
            if (size < 1 || size > 3)
                return;
            RenderSnapshot::MidiTrack::Event event;
            event.sample = std::max<std::int64_t>(0, sample);
            event.size = static_cast<std::uint8_t>(size);
            event.priority = priority;
            std::copy_n(
                message.getRawData(),
                size,
                event.data.begin());
            destination.events.push_back(event);
        };

        auto expectedEvents = std::size_t { 0 };
        for (const auto& clip : track.midiClips)
            for (const auto& note : clip.notes)
                expectedEvents += 2 + note.expressions.size()
                    + (note.footControlValue >= 0 ? 1 : 0);
        for (const auto& lane : project.automationLanes)
            if (lane.enabled
                && lane.target.type
                    == AutomationTargetType::midiChannelPressure
                && lane.target.trackId == track.id)
                expectedEvents += lane.points.size();
        destination.events.reserve(expectedEvents);

        for (const auto& lane : project.automationLanes)
        {
            if (!lane.enabled
                || lane.target.type
                    != AutomationTargetType::midiChannelPressure
                || lane.target.trackId != track.id)
            {
                continue;
            }
            for (const auto& point : lane.points)
            {
                const auto seconds =
                    lane.timebase == AutomationTimebase::seconds
                    ? point.position
                    : project.secondsAtBeat(point.position);
                const auto sample = static_cast<std::int64_t>(
                    std::llround(seconds * targetSampleRate));
                append(
                    sample,
                    juce::MidiMessage::channelPressureChange(
                        lane.target.midiChannel,
                        juce::jlimit(
                            0,
                            127,
                            static_cast<int>(
                                std::llround(
                                    (point.value
                                     + lane.trimOffset)
                                    * 127.0)))),
                    1);
            }
        }

        for (const auto& clip : track.midiClips)
        {
            if (clip.muted)
                continue;
            const auto* drumMap = project.findDrumMap(clip.drumMapId);
            for (const auto& note : clip.notes)
            {
                if (!midiNoteShouldPlay(clip, note))
                    continue;
                const auto* mapEntry = drumMap != nullptr
                    ? drumMap->entryForId(note.drumMapEntryId)
                    : nullptr;
                if (mapEntry == nullptr && drumMap != nullptr)
                    mapEntry = drumMap->entryForPitch(note.pitch);
                auto playbackPitch = note.pitch;
                if (note.roundRobinHint >= 0
                    && mapEntry != nullptr
                    && !mapEntry->roundRobinNotes.empty())
                {
                    const auto variantCount =
                        static_cast<int>(
                            mapEntry->roundRobinNotes.size())
                        + 1;
                    const auto variant =
                        note.roundRobinHint % variantCount;
                    playbackPitch = variant == 0
                        ? mapEntry->noteNumber
                        : mapEntry->roundRobinNotes[
                              static_cast<std::size_t>(
                                  variant - 1)];
                }
                const auto absoluteStartBeat =
                    clip.startBeats + note.actualStartBeats();
                auto absoluteEndBeat =
                    clip.startBeats + note.endBeats();
                if (note.chokeGroup.isNotEmpty())
                {
                    for (const auto& candidate : clip.notes)
                    {
                        if (candidate.id == note.id
                            || candidate.chokeGroup != note.chokeGroup)
                            continue;
                        const auto candidateStart = clip.startBeats
                            + candidate.actualStartBeats();
                        if (candidateStart > absoluteStartBeat + 0.0000001)
                            absoluteEndBeat = std::min(
                                absoluteEndBeat,
                                candidateStart);
                    }
                }
                const auto startSample = static_cast<std::int64_t>(
                    std::llround(
                        project.secondsAtBeat(absoluteStartBeat)
                        * targetSampleRate));
                const auto endSample = std::max(
                    startSample + 1,
                    static_cast<std::int64_t>(
                        std::llround(
                            project.secondsAtBeat(absoluteEndBeat)
                            * targetSampleRate)));
                if (note.footControlValue >= 0)
                {
                    if (mapEntry != nullptr
                        && mapEntry->footControlCC >= 0)
                    {
                        append(
                            startSample,
                            juce::MidiMessage::controllerEvent(
                                note.channel,
                                mapEntry->footControlCC,
                                note.footControlValue),
                            1);
                    }
                }
                append(
                    startSample,
                    juce::MidiMessage::noteOn(
                        note.channel,
                        playbackPitch,
                        static_cast<juce::uint8>(note.velocity)),
                    2);
                for (const auto& expression : note.expressions)
                {
                    const auto expressionBeat = absoluteStartBeat
                        + expression.offsetBeats;
                    const auto expressionSample =
                        static_cast<std::int64_t>(
                            std::llround(
                                project.secondsAtBeat(expressionBeat)
                                * targetSampleRate));
                    switch (expression.type)
                    {
                        case MidiExpressionType::pitchBend:
                            append(
                                expressionSample,
                                juce::MidiMessage::pitchWheel(
                                    note.channel,
                                    juce::jlimit(
                                        0,
                                        16383,
                                        static_cast<int>(
                                            std::llround(
                                                (expression.value + 1.0)
                                                * 8191.5)))),
                                3);
                            break;
                        case MidiExpressionType::pressure:
                            append(
                                expressionSample,
                                juce::MidiMessage::aftertouchChange(
                                    note.channel,
                                    playbackPitch,
                                    juce::jlimit(
                                        0,
                                        127,
                                        static_cast<int>(
                                            std::llround(
                                                expression.value
                                                * 127.0)))),
                                3);
                            break;
                        case MidiExpressionType::channelPressure:
                            append(
                                expressionSample,
                                juce::MidiMessage::channelPressureChange(
                                    note.channel,
                                    juce::jlimit(
                                        0,
                                        127,
                                        static_cast<int>(
                                            std::llround(
                                                expression.value
                                                * 127.0)))),
                                3);
                            break;
                        case MidiExpressionType::timbre:
                            append(
                                expressionSample,
                                juce::MidiMessage::controllerEvent(
                                    note.channel,
                                    74,
                                    juce::jlimit(
                                        0,
                                        127,
                                        static_cast<int>(
                                            std::llround(
                                                expression.value
                                                * 127.0)))),
                                3);
                            break;
                        case MidiExpressionType::controller:
                            append(
                                expressionSample,
                                juce::MidiMessage::controllerEvent(
                                    note.channel,
                                    expression.controller,
                                    juce::jlimit(
                                        0,
                                        127,
                                        static_cast<int>(
                                            std::llround(
                                                expression.value
                                                * 127.0)))),
                                3);
                            break;
                    }
                }
                append(
                    endSample,
                    juce::MidiMessage::noteOff(
                        note.channel,
                        playbackPitch,
                        static_cast<juce::uint8>(
                            note.releaseVelocity)),
                    0);
            }
        }
        std::stable_sort(
            destination.events.begin(),
            destination.events.end(),
            [](const auto& left, const auto& right)
            {
                if (left.sample != right.sample)
                    return left.sample < right.sample;
                return left.priority < right.priority;
            });
    };
    snapshot.midiTracks.reserve(midiOrder->size());
    for (const auto& trackId : *midiOrder)
    {
        const auto* track = project.findTrack(trackId);
        if (track == nullptr)
        {
            error = "A MIDI routing track became unavailable.";
            return std::nullopt;
        }
        RenderSnapshot::MidiTrack midiTrack;
        midiTrack.runtimeKey = runtimeKey(trackId);
        midiTrack.inputArmed = track->armed && project.isTrackActive(track->id);
        midiTrack.active = project.isTrackActive(track->id);
        const auto audioTrack = std::find(
            routingOrder.cbegin(),
            routingOrder.cend(),
            trackId);
        if (audioTrack != routingOrder.cend())
        {
            midiTrack.audioTrackIndex =
                static_cast<int>(std::distance(
                    routingOrder.cbegin(),
                    audioTrack));
            snapshot.tracks[static_cast<std::size_t>(
                midiTrack.audioTrackIndex)].midiTrackIndex =
                    static_cast<int>(snapshot.midiTracks.size());
        }
        midiTrack.midi.ensureSize(65536);
        compileMidiEvents(*track, midiTrack);
        snapshot.midiTracks.push_back(std::move(midiTrack));
    }
    for (const auto& connection : project.routingConnections)
    {
        if (!connection.enabled
            || connection.signalType != SignalType::midi)
            continue;
        const auto source = std::find(
            midiOrder->cbegin(),
            midiOrder->cend(),
            connection.sourceTrackId);
        const auto destination = std::find(
            midiOrder->cbegin(),
            midiOrder->cend(),
            connection.destination.trackId);
        if (source == midiOrder->cend()
            || destination == midiOrder->cend())
            continue;
        snapshot.midiTracks[static_cast<std::size_t>(
            std::distance(midiOrder->cbegin(), source))]
            .destinations.push_back(
                {
                    static_cast<int>(std::distance(
                        midiOrder->cbegin(),
                        destination)),
                    connection.midiChannel
                });
    }

    for (std::size_t index = 0; index < snapshot.tracks.size(); ++index)
    {
        const auto* source = project.findTrack(routingOrder[index]);
        if (source == nullptr)
            continue;

        auto destinationId = project.resolvedOutputTrackId(*source);
        if (destinationId != masterId)
        {
            const auto destination = std::find(routingOrder.cbegin(),
                                               routingOrder.cend(),
                                               destinationId);
            if (destination == routingOrder.cend())
            {
                error = "A routed bus became unavailable.";
                return std::nullopt;
            }
            snapshot.tracks[index].destinationIndex = static_cast<int>(
                std::distance(routingOrder.cbegin(), destination));
        }

        while (destinationId.isNotEmpty() && destinationId != masterId)
        {
            const auto* destination = project.findTrack(destinationId);
            if (destination == nullptr)
                break;
            const auto destinationPosition = std::find(routingOrder.cbegin(),
                                                       routingOrder.cend(),
                                                       destinationId);
            if (destinationPosition == routingOrder.cend())
                break;
            const auto destinationIndex = static_cast<std::size_t>(
                std::distance(routingOrder.cbegin(), destinationPosition));
            const auto gain = juce::Decibels::decibelsToGain(
                destination->volumeDecibels);
            snapshot.tracks[index].offlineRoutingGainLeft *= gain
                * (destination->pan > 0.0f ? 1.0f - destination->pan : 1.0f);
            snapshot.tracks[index].offlineRoutingGainRight *= gain
                * (destination->pan < 0.0f ? 1.0f + destination->pan : 1.0f);
            snapshot.tracks[index].offlineRouteAudible =
                snapshot.tracks[index].offlineRouteAudible
                && snapshot.tracks[destinationIndex].audible;
            destinationId = project.resolvedOutputTrackId(*destination);
        }
    }

    for (const auto& compiledRoute : compiledRouting->routes)
    {
        if (compiledRoute.kind == RouteKind::mainOutput
            || compiledRoute.sourceTrackIndex < 0
            || compiledRoute.sourceTrackIndex
                >= static_cast<int>(snapshot.tracks.size()))
            continue;

        if (compiledRoute.sourceInsertId.isNotEmpty())
        {
            const auto* sourceTrack = project.findTrack(
                compiledRoute.sourceTrackId);
            const auto sourceInsert = sourceTrack != nullptr
                ? std::find_if(
                      sourceTrack->inserts.cbegin(),
                      sourceTrack->inserts.cend(),
                      [&compiledRoute](const auto& insert)
                      {
                          return insert.id
                              == compiledRoute.sourceInsertId;
                      })
                : std::vector<PluginInsert>::const_iterator {};
            const auto* descriptor =
                sourceTrack != nullptr
                        && sourceInsert
                            != sourceTrack->inserts.cend()
                    ? DeviceRegistry::descriptor(
                          sourceInsert->pluginIdentifier)
                    : nullptr;
            const auto busCount = descriptor != nullptr ? static_cast<int>(descriptor->outputBuses.size())
                : sourceTrack != nullptr && sourceInsert != sourceTrack->inserts.cend()
                    ? sourceInsert->outputBusNames.size() : 0;
            if (compiledRoute.sourceBusIndex <= 0 || compiledRoute.sourceBusIndex >= busCount)
            {
                error =
                    "A processor-output route references an unavailable output bus.";
                return std::nullopt;
            }
        }

        RenderTrack::Route route;
        route.id = compiledRoute.id;
        route.kind = compiledRoute.kind;
        route.tap = compiledRoute.tap;
        route.sourceInsertId = compiledRoute.sourceInsertId;
        route.sourceBusIndex = compiledRoute.sourceBusIndex;
        route.destinationIndex = compiledRoute.destinationTrackIndex;
        route.destinationInsertId = compiledRoute.destinationInsertId;
        if (route.kind == RouteKind::sidechain
            && route.destinationIndex >= 0
            && route.destinationIndex
                < static_cast<int>(snapshot.tracks.size()))
        {
            auto& destination = snapshot.tracks[
                static_cast<std::size_t>(route.destinationIndex)];
            const auto existing = std::find_if(
                destination.sidechains.cbegin(),
                destination.sidechains.cend(),
                [&route](const auto& sidechain)
                {
                    return sidechain.insertId
                        == route.destinationInsertId;
                });
            if (existing == destination.sidechains.cend())
            {
                route.destinationSidechainIndex =
                    static_cast<int>(destination.sidechains.size());
                destination.sidechains.push_back({
                    route.destinationInsertId
                });
            }
            else
            {
                route.destinationSidechainIndex =
                    static_cast<int>(std::distance(
                        destination.sidechains.cbegin(),
                        existing));
            }
        }
        route.hardwareFirstChannel = compiledRoute.hardwareFirstChannel;
        route.hardwareChannels = compiledRoute.hardwareChannels;
        route.gain = compiledRoute.gain;
        route.pan = compiledRoute.pan;
        snapshot.tracks[static_cast<std::size_t>(
            compiledRoute.sourceTrackIndex)].routes.push_back(std::move(route));
    }

    if (const auto controlRoom = std::find_if(
            project.tracks.cbegin(),
            project.tracks.cend(),
            [](const auto& track)
            {
                return track.type == TrackType::controlRoom
                    && track.parentTrackId.isEmpty();
            });
        controlRoom != project.tracks.cend())
    {
        const auto route = std::find_if(
            project.routingConnections.cbegin(),
            project.routingConnections.cend(),
            [&masterId, controlRoom](const auto& connection)
            {
                return connection.enabled
                    && connection.kind == RouteKind::controlRoom
                    && connection.sourceTrackId == masterId
                    && connection.destination.trackId == controlRoom->id;
            });
        snapshot.controlRoomEnabled = route != project.routingConnections.cend();
        snapshot.controlRoomRuntimeKey = runtimeKey(controlRoom->id);
        snapshot.controlRoomGain = juce::Decibels::decibelsToGain(
            controlRoom->volumeDecibels);
        snapshot.controlRoomPan = controlRoom->pan;
        snapshot.controlRoomOutputChannel = controlRoom->hardwareOutputChannel;
        snapshot.controlRoomMuted = controlRoom->muted;
        snapshot.controlRoomDimmed = controlRoom->controlRoomDimmed;
        snapshot.controlRoomDimGain = juce::Decibels::decibelsToGain(
            controlRoom->controlRoomDimDecibels);
        snapshot.controlRoomMono = controlRoom->controlRoomMono;
        snapshot.controlRoomPolarityInverted =
            controlRoom->polarityInverted;
    }
    snapshot.offlineTrackLeft.resize(snapshot.tracks.size(), 0.0f);
    snapshot.offlineTrackRight.resize(snapshot.tracks.size(), 0.0f);

    for (const auto& lane : project.automationLanes)
    {
        if (!lane.enabled || !project.isTrackActive(lane.target.trackId))
            continue;
        if (lane.target.type
            == AutomationTargetType::midiChannelPressure)
            continue;
        auto compiled = AutomationScheduler::compile(
            project,
            lane,
            targetSampleRate,
            error);
        if (!compiled.has_value())
            return std::nullopt;

        if (lane.target.trackId == masterId)
        {
            switch (lane.target.type)
            {
                case AutomationTargetType::trackVolume:
                    snapshot.masterVolumeAutomation = *compiled;
                    break;
                case AutomationTargetType::trackPan:
                    snapshot.masterPanAutomation = *compiled;
                    break;
                case AutomationTargetType::trackMute:
                    snapshot.masterMuteAutomation = *compiled;
                    break;
                case AutomationTargetType::trackPolarity:
                    snapshot.masterPolarityAutomation = *compiled;
                    break;
                case AutomationTargetType::vcaVolume:
                case AutomationTargetType::sendGain:
                case AutomationTargetType::sendPan:
                case AutomationTargetType::sendMute:
                case AutomationTargetType::controlRoomDim:
                case AutomationTargetType::midiChannelPressure:
                    break;
                case AutomationTargetType::pluginParameter:
                case AutomationTargetType::deviceParameter:
                    snapshot.masterPluginAutomation.push_back({
                        lane.target.insertId,
                        lane.target.parameterId,
                        lane.target.parameterIndex,
                        *compiled
                    });
                    break;
            }
            continue;
        }

        const auto* automationTrack = project.findTrack(
            lane.target.trackId);
        if (automationTrack != nullptr
            && automationTrack->type == TrackType::controlRoom)
        {
            switch (lane.target.type)
            {
                case AutomationTargetType::trackVolume:
                    snapshot.controlRoomVolumeAutomation = *compiled;
                    break;
                case AutomationTargetType::trackPan:
                    snapshot.controlRoomPanAutomation = *compiled;
                    break;
                case AutomationTargetType::trackMute:
                    snapshot.controlRoomMuteAutomation = *compiled;
                    break;
                case AutomationTargetType::controlRoomDim:
                    snapshot.controlRoomDimAutomation = *compiled;
                    break;
                case AutomationTargetType::trackPolarity:
                    snapshot.controlRoomPolarityAutomation = *compiled;
                    break;
                case AutomationTargetType::pluginParameter:
                case AutomationTargetType::deviceParameter:
                    snapshot.controlRoomPluginAutomation.push_back({
                        lane.target.insertId,
                        lane.target.parameterId,
                        lane.target.parameterIndex,
                        *compiled
                    });
                    break;
                case AutomationTargetType::vcaVolume:
                case AutomationTargetType::sendGain:
                case AutomationTargetType::sendPan:
                case AutomationTargetType::sendMute:
                case AutomationTargetType::midiChannelPressure:
                    break;
            }
            continue;
        }

        const auto trackPosition = std::find(
            routingOrder.cbegin(),
            routingOrder.cend(),
            lane.target.trackId);
        if (lane.target.type == AutomationTargetType::vcaVolume)
        {
            const auto* vca = project.findTrack(lane.target.trackId);
            if (vca == nullptr || vca->type != TrackType::vca)
            {
                error = "VCA automation targets an unavailable VCA.";
                return std::nullopt;
            }
            for (const auto& controlledId : vca->controlledTrackIds)
            {
                const auto controlled = std::find(
                    routingOrder.cbegin(),
                    routingOrder.cend(),
                    controlledId);
                if (controlled != routingOrder.cend())
                {
                    snapshot.tracks[static_cast<std::size_t>(
                        std::distance(routingOrder.cbegin(), controlled))]
                        .vcaAutomation = *compiled;
                }
            }
            continue;
        }
        if (trackPosition == routingOrder.cend())
        {
            if (lane.target.type == AutomationTargetType::pluginParameter
                || lane.target.type
                    == AutomationTargetType::deviceParameter)
            {
                for (auto& renderTrack : snapshot.tracks)
                {
                    const auto source = std::find_if(
                        renderTrack.sources.begin(),
                        renderTrack.sources.end(),
                        [&lane](const auto& candidate)
                        {
                            return candidate.trackId
                                == lane.target.trackId;
                        });
                    if (source != renderTrack.sources.end())
                    {
                        source->pluginAutomation.push_back({
                            lane.target.insertId,
                            lane.target.parameterId,
                            lane.target.parameterIndex,
                            *compiled
                        });
                        break;
                    }
                }
            }
            continue;
        }

        auto& renderTrack = snapshot.tracks[static_cast<std::size_t>(
            std::distance(routingOrder.cbegin(), trackPosition))];
        switch (lane.target.type)
        {
            case AutomationTargetType::trackVolume:
                renderTrack.volumeAutomation = *compiled;
                break;
            case AutomationTargetType::trackPan:
                renderTrack.panAutomation = *compiled;
                break;
            case AutomationTargetType::trackMute:
                renderTrack.muteAutomation = *compiled;
                break;
            case AutomationTargetType::trackPolarity:
                renderTrack.polarityAutomation = *compiled;
                break;
            case AutomationTargetType::sendGain:
            case AutomationTargetType::sendPan:
            case AutomationTargetType::sendMute:
            {
                const auto route = std::find_if(
                    renderTrack.routes.begin(),
                    renderTrack.routes.end(),
                    [&lane](const auto& candidate)
                    {
                        return candidate.id == lane.target.routeId;
                    });
                if (route == renderTrack.routes.end())
                {
                    error = "Route automation target is unavailable.";
                    return std::nullopt;
                }
                if (lane.target.type == AutomationTargetType::sendGain)
                    route->gainAutomation = *compiled;
                else if (lane.target.type == AutomationTargetType::sendPan)
                    route->panAutomation = *compiled;
                else
                    route->muteAutomation = *compiled;
                break;
            }
            case AutomationTargetType::vcaVolume:
            case AutomationTargetType::controlRoomDim:
            case AutomationTargetType::midiChannelPressure:
                break;
            case AutomationTargetType::pluginParameter:
            case AutomationTargetType::deviceParameter:
                renderTrack.pluginAutomation.push_back({
                    lane.target.insertId,
                    lane.target.parameterId,
                    lane.target.parameterIndex,
                    *compiled
                });
                break;
        }
    }

    configureRuntimeTiming(snapshot, pluginRequests);

#if defined(STUDIO_DUO_TESTING)
    if (testingMediaPreparationHook)
        testingMediaPreparationHook();
#endif
    for (const auto& [path, revision] : sourceRevisions)
    {
        const auto current = readMediaFileRevision(juce::File(path), error);
        if (!current)
            return std::nullopt;
        if (*current != revision)
        {
            error = "Media changed while preparing playback. Retry the edit: "
                + juce::File(path).getFileName();
            return std::nullopt;
        }
    }
    return snapshot;
}

void StudioAudioEngine::resolvePluginAutomationParameterIds(
    const RenderSnapshot& snapshot,
    const std::vector<PluginRuntimeStatus>& statuses) const
{
    const auto resolve = [&statuses](
        std::uint64_t key,
        auto& lanes)
    {
        for (auto& lane : lanes)
        {
            if (lane.parameterId.isEmpty())
                continue;
            const auto status = std::find_if(
                statuses.begin(),
                statuses.end(),
                [key, &lane](const auto& candidate)
                {
                    return runtimeKey(candidate.trackId) == key
                        && candidate.insertId == lane.insertId;
                });
            if (status == statuses.end())
            {
                lane.resolveParameterIndex(-1);
                continue;
            }

            lane.resolveParameterIndex(-1);
            for (const auto& parameter : status->parameters)
            {
                if (parameter.automatable
                    && parameter.id == lane.parameterId)
                {
                    lane.resolveParameterIndex(
                        parameter.index);
                    break;
                }
            }
        }
    };

    for (auto& track : snapshot.tracks)
    {
        resolve(track.runtimeKey, track.pluginAutomation);
        for (auto& source : track.sources)
            resolve(source.runtimeKey, source.pluginAutomation);
    }
    resolve(
        snapshot.masterRuntimeKey,
        snapshot.masterPluginAutomation);
    resolve(
        snapshot.controlRoomRuntimeKey,
        snapshot.controlRoomPluginAutomation);
}

void StudioAudioEngine::startPluginSnapshotRefreshLocked()
{
    if (!pluginSnapshotRefreshPending
        || pluginSnapshotRefreshRunning
        || activeSnapshotTemplate == nullptr)
        return;

    pluginSnapshotRefreshRunning = true;
    const auto snapshotTemplate = activeSnapshotTemplate;
    const auto requests = activePluginRequests;
    const auto generation = activePluginGeneration;
    const auto runtimeIndex = activePluginRuntime.load(
        std::memory_order_acquire);
    const auto snapshotRevision = activeSnapshotRevision;
    const auto refreshRevision =
        pluginSnapshotRefreshRevision;
    pluginRuntimeBuilder.addJob(
        [this,
         snapshotTemplate,
         requests,
         generation,
         runtimeIndex,
         snapshotRevision,
         refreshRevision]() mutable
        {
            if (shuttingDown.load(std::memory_order_acquire))
            {
                const juce::ScopedLock lock(pluginRequestLock);
                pluginSnapshotRefreshRunning = false;
                return;
            }

            auto refreshed = *snapshotTemplate;
            const juce::ScopedLock lock(pluginRequestLock);
            if (snapshotRevision == activeSnapshotRevision
                && refreshRevision
                    == pluginSnapshotRefreshRevision
                && snapshotTemplate == activeSnapshotTemplate)
            {
                const auto destination =
                    chooseWritableSnapshot();
                const auto sourceSnapshotIndex =
                    static_cast<int>(
                        (activeRenderPair.load(
                             std::memory_order_acquire)
                         >> 2)
                        & 0x3);
                configureRuntimeTiming(
                    refreshed,
                    requests,
                    destination);
                mergeSnapshotTransitionHandoffs(
                    refreshed,
                    sourceSnapshotIndex,
                    -1);
                const auto refreshedTemplate =
                    std::make_shared<RenderSnapshot>(refreshed);
                activeSnapshotTemplate = refreshedTemplate;
                ++activeSnapshotRevision;
                snapshots[static_cast<std::size_t>(destination)] =
                    std::move(refreshed);
                snapshotGenerations[
                    static_cast<std::size_t>(destination)].store(
                    generation,
                    std::memory_order_release);
                activeSnapshot.store(
                    destination,
                    std::memory_order_release);
                activeRenderPair.store(
                    renderPair(
                        generation,
                        destination,
                        runtimeIndex),
                    std::memory_order_release);
                pluginSnapshotRefreshPending = false;
            }
            pluginSnapshotRefreshRunning = false;
            if (pluginSnapshotRefreshPending
                && !shuttingDown.load(std::memory_order_acquire))
                startPluginSnapshotRefreshLocked();
        });
}

void StudioAudioEngine::configureDelayCompensator(
    RenderSource::DelayCompensator& delay,
    int samples,
    int processingQuantum,
    int transitionProgressSlot)
{
    const auto previousDelay = delay.delaySamples;
    const auto nextDelay = std::clamp(
        samples,
        0,
        std::numeric_limits<int>::max() - 1);
    const auto requiredCapacity = nextDelay + 1;
    if (delay.state != nullptr
        && previousDelay == nextDelay)
    {
        if (transitionProgressSlot >= 0
            && delay.transition.has_value())
        {
            const auto nextSlot = std::clamp(
                transitionProgressSlot,
                0,
                2);
            if (nextSlot
                != delay.transition->positionSlot)
            {
                const auto previousSlot =
                    delay.transition->positionSlot;
                auto sourceMask =
                    delay.state->transitionHandoffMasks[
                        static_cast<std::size_t>(
                            previousSlot)].load(
                        std::memory_order_acquire)
                    | (1 << previousSlot);
                auto position =
                    delay.state->transitionPositions[
                        static_cast<std::size_t>(
                            previousSlot)].load(
                        std::memory_order_acquire);
                for (auto slot = 0; slot < 3; ++slot)
                {
                    if ((sourceMask & (1 << slot)) == 0)
                        continue;
                    position = std::max(
                        position,
                        delay.state->transitionPositions[
                            static_cast<std::size_t>(
                                slot)].load(
                            std::memory_order_acquire));
                }
                delay.state->transitionPositions[
                    static_cast<std::size_t>(
                        nextSlot)].store(
                    position,
                    std::memory_order_release);
                sourceMask &= ~(1 << nextSlot);
                delay.state->transitionHandoffMasks[
                    static_cast<std::size_t>(nextSlot)].store(
                    sourceMask,
                    std::memory_order_release);
                delay.transition->positionSlot = nextSlot;
            }
        }
        return;
    }

    auto targetState = delay.state;
    if (targetState == nullptr
        || targetState->buffer.getNumSamples()
            < requiredCapacity)
    {
        targetState = std::make_shared<
            RenderSource::DelayCompensator::State>();
        const auto headroom = std::max<std::int64_t>(
            static_cast<std::int64_t>(
                processingQuantum)
                * 4,
            nextDelay);
        const auto allocatedCapacity =
            static_cast<int>(std::min<std::int64_t>(
                std::numeric_limits<int>::max(),
                static_cast<std::int64_t>(
                    requiredCapacity)
                    + headroom));
        targetState->buffer.setSize(
            2,
            std::max(1, allocatedCapacity),
            false,
            true,
            false);
        targetState->buffer.clear();
    }

    std::optional<
        RenderSource::DelayCompensator::Transition>
        transition;
    if (delay.state != nullptr
        && delay.state->buffer.getNumSamples() > 0)
    {
        transition.emplace();
        transition->sourceState = delay.state;
        transition->sourceDelaySamples = previousDelay;
        const auto availableHistory =
            targetState == delay.state
            ? std::min<std::int64_t>(
                  targetState->buffer.getNumSamples() - 1,
                  targetState->samplesWritten.load(
                      std::memory_order_acquire))
            : 0;
        transition->warmupSamples = std::max(
            0,
            nextDelay - static_cast<int>(availableHistory));
        transition->fadeSamples = std::max(
            1,
            processingQuantum);
        transition->positionSlot = transitionProgressSlot >= 0
            ? std::clamp(transitionProgressSlot, 0, 2)
            : targetState == delay.state
                  && delay.transition.has_value()
            ? (delay.transition->positionSlot + 1) % 3
            : 0;
        targetState->transitionPositions[
            static_cast<std::size_t>(
                transition->positionSlot)].store(
            0,
            std::memory_order_release);
        targetState->transitionHandoffMasks[
            static_cast<std::size_t>(
                transition->positionSlot)].store(
            0,
            std::memory_order_release);
    }
    delay.delaySamples = nextDelay;
    delay.state = std::move(targetState);
    delay.transition = std::move(transition);
}

void StudioAudioEngine::configureRuntimeTiming(
    RenderSnapshot& snapshot,
    const std::vector<PluginRuntimeRequest>& pluginRequests,
    int transitionProgressSlot) const
{
    std::map<std::uint64_t, PluginRack::Timing> timing;
    std::map<std::uint64_t, std::map<juce::String, std::int64_t>> inputLatency;
    std::vector<RenderSnapshot::RackDelay> rackDelays;
    for (const auto& request : pluginRequests)
    {
        const auto key = runtimeKey(request.trackId);
        if (timing.contains(key))
            continue;
        const auto inserts = runtimeRackInserts(pluginRequests, request.trackId, snapshot.processingQuantum);
        timing[key] = PluginRack::measure(inserts, {}, &inputLatency[key]);
        for (const auto& insert : inserts)
        {
            if (insert.kind != PluginInsertKind::parallelSplitter)
                continue;
            const auto maximumLatency = PluginRack::measure(inserts, {}, nullptr, insert.id).latencySamples;
            for (const auto& branch : inserts)
            {
                if (branch.containerId != insert.id)
                    continue;
                const auto previous = std::find_if(snapshot.rackDelays.cbegin(), snapshot.rackDelays.cend(),
                    [key, &branch](const auto& delay)
                    { return delay.runtimeKey == key && delay.insertId == branch.id; });
                RenderSnapshot::RackDelay delay;
                delay.runtimeKey = key;
                delay.insertId = branch.id;
                if (previous != snapshot.rackDelays.cend())
                    delay.compensation = previous->compensation;
                const auto branchLatency = PluginRack::measure(inserts, {}, nullptr, branch.id).latencySamples;
                configureDelayCompensator(delay.compensation,
                    static_cast<int>(maximumLatency - branchLatency), snapshot.processingQuantum,
                    transitionProgressSlot);
                rackDelays.push_back(std::move(delay));
            }
        }
    }
    snapshot.rackDelays = std::move(rackDelays);
    const auto latencyForKey =
        [&timing](std::uint64_t key)
    {
        const auto found = timing.find(key);
        return found == timing.cend() ? 0 : static_cast<int>(found->second.latencySamples);
    };
    const auto latencyBeforeInsert =
        [&inputLatency](
            std::uint64_t key,
            const juce::String& insertId)
    {
        const auto track = inputLatency.find(key);
        if (track == inputLatency.cend())
            return 0;
        const auto insert = track->second.find(insertId);
        return insert == track->second.cend() ? 0 : static_cast<int>(insert->second);
    };
    const auto tailForKey = [&timing](std::uint64_t key)
    {
        const auto found = timing.find(key);
        return found == timing.cend() ? 0.0 : found->second.tailSeconds;
    };
    std::vector<int> inputLatencies(snapshot.tracks.size(), 0);
    std::vector<double> inputTails(snapshot.tracks.size(), 0.0);
    std::vector<double> outputTails(snapshot.tracks.size(), 0.0);
    auto masterInputLatency = 0;
    auto masterInputTail = 0.0;
    for (std::size_t index = 0; index < snapshot.tracks.size(); ++index)
    {
        auto& track = snapshot.tracks[index];
        auto maximumSourceLatency = 0;
        auto maximumSourceTail = 0.0;
        for (auto& source : track.sources)
        {
            source.runtimeLatencySamples = source.isParentContent
                ? 0
                : latencyForKey(source.runtimeKey);
            maximumSourceLatency = std::max(maximumSourceLatency,
                                            source.runtimeLatencySamples);
            maximumSourceTail = std::max(maximumSourceTail,
                                         source.isParentContent
                                             ? 0.0
                                             : tailForKey(source.runtimeKey));
        }

        const auto alignedInputLatency = std::max(maximumSourceLatency,
                                                 inputLatencies[index]);
        for (auto& source : track.sources)
            configureDelayCompensator(
                source.compensation,
                alignedInputLatency - source.runtimeLatencySamples,
                snapshot.processingQuantum,
                transitionProgressSlot);

        track.runtimeLatencySamples = alignedInputLatency
            + latencyForKey(track.runtimeKey);
        outputTails[index] = std::max(maximumSourceTail, inputTails[index])
            + tailForKey(track.runtimeKey);
        const auto propagateTo = [&](int destinationIndex)
        {
            if (destinationIndex < 0)
                return;
            const auto destination = static_cast<std::size_t>(destinationIndex);
            inputLatencies[destination] = std::max(inputLatencies[destination],
                                                  track.runtimeLatencySamples);
            inputTails[destination] = std::max(inputTails[destination],
                                              outputTails[index]);
        };
        if (track.destinationIndex >= 0)
            propagateTo(track.destinationIndex);
        else
        {
            masterInputLatency = std::max(masterInputLatency,
                                          track.runtimeLatencySamples);
            masterInputTail = std::max(masterInputTail, outputTails[index]);
        }
        for (const auto& route : track.routes)
            if (route.kind == RouteKind::send
                || route.kind == RouteKind::sidechain)
                propagateTo(route.destinationIndex);
    }

    for (auto& track : snapshot.tracks)
    {
        const auto destinationLatency = track.destinationIndex >= 0
            ? inputLatencies[static_cast<std::size_t>(track.destinationIndex)]
            : masterInputLatency;
        configureDelayCompensator(
            track.compensation,
            destinationLatency - track.runtimeLatencySamples,
            snapshot.processingQuantum,
            transitionProgressSlot);
        for (auto& route : track.routes)
        {
            auto routeDestinationLatency = route.destinationIndex >= 0
                ? inputLatencies[static_cast<std::size_t>(
                      route.destinationIndex)]
                : track.runtimeLatencySamples;
            if (route.kind == RouteKind::sidechain
                && route.destinationIndex >= 0)
            {
                const auto& destination = snapshot.tracks[
                    static_cast<std::size_t>(
                        route.destinationIndex)];
                routeDestinationLatency += latencyBeforeInsert(
                    destination.runtimeKey,
                    route.destinationInsertId);
            }
            configureDelayCompensator(
                route.compensation,
                routeDestinationLatency - track.runtimeLatencySamples,
                snapshot.processingQuantum,
                transitionProgressSlot);
            route.processingBuffer.clear();
        }
    }

    const auto masterLatency = latencyForKey(snapshot.masterRuntimeKey);
    configureDelayCompensator(
        snapshot.clickCompensation,
        masterInputLatency + masterLatency,
        snapshot.processingQuantum,
        transitionProgressSlot);
    snapshot.lengthSamples = snapshot.contentLengthSamples
        + masterInputLatency
        + masterLatency
        + static_cast<std::int64_t>(
            std::ceil((masterInputTail + tailForKey(snapshot.masterRuntimeKey))
                      * snapshot.sampleRate));
}

std::optional<juce::AudioBuffer<float>> StudioAudioEngine::readAndResample(
    const juce::File& source,
    double targetSampleRate,
    juce::String& error)
{
#if defined(STUDIO_DUO_TESTING)
    testingSourceReadCount.fetch_add(1, std::memory_order_relaxed);
#endif
    auto reader = std::unique_ptr<juce::AudioFormatReader>(
        formatManager.createReaderFor(source));
    if (reader == nullptr)
    {
        error = "Could not decode " + source.getFileName() + ".";
        return std::nullopt;
    }

    if (reader->lengthInSamples <= 0
        || reader->lengthInSamples > static_cast<std::int64_t>(std::numeric_limits<int>::max()))
    {
        error = "Audio file is empty or too large for the current vertical slice: " + source.getFileName();
        return std::nullopt;
    }

    const auto sourceChannels = juce::jlimit(1, 2, static_cast<int>(reader->numChannels));
    if (!boundedAudioSampleCount(static_cast<double>(reader->lengthInSamples), sourceChannels, error))
        return std::nullopt;
    const auto sourceLength = static_cast<int>(reader->lengthInSamples);
    juce::AudioBuffer<float> sourceBuffer(sourceChannels, sourceLength);
    if (!reader->read(&sourceBuffer, 0, sourceLength, 0, true, sourceChannels > 1))
    {
        error = "Could not read audio samples from " + source.getFileName() + ".";
        return std::nullopt;
    }
    if (juce::exactlyEqual(reader->sampleRate, targetSampleRate))
        return sourceBuffer;

    const auto targetCount = boundedAudioSampleCount(
        static_cast<double>(sourceLength) * targetSampleRate / reader->sampleRate, sourceChannels, error);
    if (!targetCount)
        return std::nullopt;
    const auto targetLength = *targetCount;
    juce::AudioBuffer<float> targetBuffer(sourceChannels, targetLength);
    const auto sourcePerTarget = reader->sampleRate / targetSampleRate;

    for (int channel = 0; channel < sourceChannels; ++channel)
    {
        const auto* sourceSamples = sourceBuffer.getReadPointer(channel);
        auto* targetSamples = targetBuffer.getWritePointer(channel);

        for (int sample = 0; sample < targetLength; ++sample)
        {
            const auto sourcePosition = static_cast<double>(sample) * sourcePerTarget;
            const auto first = juce::jlimit(0, sourceLength - 1, static_cast<int>(sourcePosition));
            const auto second = juce::jmin(sourceLength - 1, first + 1);
            const auto fraction = static_cast<float>(sourcePosition - static_cast<double>(first));
            targetSamples[sample] = sourceSamples[first]
                + (sourceSamples[second] - sourceSamples[first]) * fraction;
        }
    }

    return targetBuffer;
}

std::optional<juce::AudioBuffer<float>> StudioAudioEngine::processClipAudio(
    const AudioClip& clip,
    const juce::AudioBuffer<float>& source,
    double targetSampleRate,
    juce::String& error) const
{
    if (targetSampleRate <= 0.0
        || source.getNumChannels() <= 0
        || source.getNumSamples() <= 0
        || clip.durationSeconds <= 0.0)
    {
        error = "The clip cannot be prepared for elastic playback.";
        return std::nullopt;
    }

    const auto channels = juce::jlimit(1, 2, source.getNumChannels());
    const auto outputSamples = boundedAudioSampleCount(clip.durationSeconds * targetSampleRate, channels, error);
    if (!outputSamples)
        return std::nullopt;
    const auto outputLength = *outputSamples;
    juce::AudioBuffer<float> output(channels, outputLength);
    output.clear();

    std::vector<std::pair<double, double>> points;
    points.emplace_back(0.0, clip.sourceSecondsAt(0.0));
    for (const auto& marker : clip.warpMarkers)
    {
        if (marker.timelineOffsetSeconds > 0.0
            && marker.timelineOffsetSeconds < clip.durationSeconds)
            points.emplace_back(marker.timelineOffsetSeconds,
                                clip.sourceSecondsAt(
                                    marker.timelineOffsetSeconds));
    }
    points.emplace_back(clip.durationSeconds,
                        clip.sourceSecondsAt(clip.durationSeconds));
    std::stable_sort(points.begin(),
                     points.end(),
                     [](const auto& left, const auto& right)
                     {
                         return left.first < right.first;
                     });

    for (std::size_t point = 0; point + 1 < points.size(); ++point)
    {
        const auto timelineStart = points[point].first;
        const auto timelineEnd = points[point + 1].first;
        const auto sourceStart = points[point].second;
        const auto sourceEnd = points[point + 1].second;
        const auto segmentOutputStart = static_cast<int>(
            std::llround(timelineStart * targetSampleRate));
        const auto segmentOutputEnd = std::min(
            outputLength,
            static_cast<int>(std::llround(timelineEnd * targetSampleRate)));
        const auto segmentOutputLength = segmentOutputEnd - segmentOutputStart;
        const auto inputSamples = boundedAudioSampleCount(std::abs(sourceEnd - sourceStart) * targetSampleRate,
                                                           channels, error);
        if (!inputSamples)
            return std::nullopt;
        const auto segmentInputLength = *inputSamples;
        if (segmentOutputLength <= 0)
            continue;

        juce::AudioBuffer<float> input(channels, segmentInputLength);
        for (int channel = 0; channel < channels; ++channel)
        {
            for (int sample = 0; sample < segmentInputLength; ++sample)
            {
                // Source intervals are half-open, including the reversed read direction.
                const auto progress = (static_cast<double>(sample) + (sourceEnd < sourceStart ? 1.0 : 0.0))
                    / static_cast<double>(segmentInputLength);
                const auto sourceSeconds = sourceStart
                    + (sourceEnd - sourceStart) * progress;
                const auto sourceSample = juce::jlimit(
                    0.0,
                    static_cast<double>(source.getNumSamples() - 1),
                    sourceSeconds * targetSampleRate);
                const auto first = static_cast<int>(std::floor(sourceSample));
                const auto second = std::min(first + 1,
                                             source.getNumSamples() - 1);
                const auto fraction = static_cast<float>(
                    sourceSample - static_cast<double>(first));
                const auto firstValue = source.getSample(channel, first);
                const auto secondValue = source.getSample(channel, second);
                input.setSample(channel,
                                sample,
                                firstValue + (secondValue - firstValue) * fraction);
            }
        }

        if (std::abs(static_cast<double>(segmentInputLength)
                     / static_cast<double>(segmentOutputLength)
                     - 1.0)
            < 0.0001)
        {
            for (int channel = 0; channel < channels; ++channel)
                output.copyFrom(channel,
                                segmentOutputStart,
                                input,
                                channel,
                                0,
                                std::min(segmentInputLength,
                                         segmentOutputLength));
            continue;
        }

        signalsmith::stretch::SignalsmithStretch<float> stretch;
        if (clip.stretchMode == StretchMode::drums)
            stretch.presetCheaper(channels,
                                  static_cast<float>(targetSampleRate));
        else
            stretch.presetDefault(channels,
                                  static_cast<float>(targetSampleRate));
        const auto inputLatency = stretch.inputLatency();
        const auto outputLatency = stretch.outputLatency();
        juce::AudioBuffer<float> paddedInput(channels,
                                             segmentInputLength
                                                 + inputLatency);
        paddedInput.clear();
        for (int channel = 0; channel < channels; ++channel)
            paddedInput.copyFrom(channel,
                                 0,
                                 input,
                                 channel,
                                 0,
                                 segmentInputLength);
        juce::AudioBuffer<float> paddedOutput(channels,
                                              segmentOutputLength
                                                  + outputLatency);
        paddedOutput.clear();

        std::array<float*, 2> inputPointers {};
        std::array<float*, 2> outputPointers {};
        for (int channel = 0; channel < channels; ++channel)
        {
            inputPointers[static_cast<std::size_t>(channel)]
                = paddedInput.getWritePointer(channel);
            outputPointers[static_cast<std::size_t>(channel)]
                = paddedOutput.getWritePointer(channel);
        }
        stretch.seek(inputPointers.data(),
                     inputLatency,
                     static_cast<double>(segmentInputLength)
                         / static_cast<double>(segmentOutputLength));
        for (int channel = 0; channel < channels; ++channel)
            inputPointers[static_cast<std::size_t>(channel)] += inputLatency;
        stretch.process(inputPointers.data(),
                        segmentInputLength,
                        outputPointers.data(),
                        segmentOutputLength);
        for (int channel = 0; channel < channels; ++channel)
            outputPointers[static_cast<std::size_t>(channel)]
                += segmentOutputLength;
        stretch.flush(outputPointers.data(), outputLatency);

        for (int channel = 0; channel < channels; ++channel)
        {
            for (int sample = 0;
                 sample < outputLatency
                     && outputLatency + sample < paddedOutput.getNumSamples();
                 ++sample)
            {
                const auto trimmed = paddedOutput.getSample(
                    channel,
                    outputLatency - 1 - sample);
                paddedOutput.addSample(channel,
                                       outputLatency + sample,
                                       -trimmed);
            }
            output.copyFrom(channel,
                            segmentOutputStart,
                            paddedOutput,
                            channel,
                            outputLatency,
                            segmentOutputLength);
        }
    }
    return output;
}

void StudioAudioEngine::mixSample(RenderSnapshot& snapshot,
                                  std::int64_t timelineSample,
                                  float& left,
                                  float& right) noexcept
{
    if (!snapshot.masterAudible)
        return;

    std::fill(snapshot.offlineTrackLeft.begin(),
              snapshot.offlineTrackLeft.end(),
              0.0f);
    std::fill(snapshot.offlineTrackRight.begin(),
              snapshot.offlineTrackRight.end(),
              0.0f);
    auto masterLeft = 0.0f;
    auto masterRight = 0.0f;

    const auto routeSample = [&snapshot, timelineSample](
                                 const RenderTrack& track,
                                 RouteTap tap,
                                 float sourceLeft,
                                 float sourceRight)
    {
        if (!track.audible)
            return;
        for (const auto& route : track.routes)
        {
            if (route.kind != RouteKind::send
                || route.tap != tap
                || route.destinationIndex < 0)
                continue;
            if (automatedSwitch(
                    route.muteAutomation,
                    timelineSample,
                    false))
                continue;
            const auto gain = automatedVolumeGain(
                route.gainAutomation,
                timelineSample,
                route.gain);
            const auto pan = automatedPan(
                route.panAutomation,
                timelineSample,
                route.pan);
            prepareSingleChannelPan(
                sourceLeft,
                sourceRight,
                pan);
            const auto leftGain = gain
                * (pan > 0.0f ? 1.0f - pan : 1.0f);
            const auto rightGain = gain
                * (pan < 0.0f ? 1.0f + pan : 1.0f);
            const auto destination = static_cast<std::size_t>(
                route.destinationIndex);
            snapshot.offlineTrackLeft[destination] += sourceLeft * leftGain;
            snapshot.offlineTrackRight[destination] += sourceRight * rightGain;
        }
    };

    for (std::size_t trackIndex = 0;
         trackIndex < snapshot.tracks.size();
         ++trackIndex)
    {
        const auto& track = snapshot.tracks[trackIndex];
        if (!track.processing)
            continue;

        auto trackLeft = snapshot.offlineTrackLeft[trackIndex];
        auto trackRight = snapshot.offlineTrackRight[trackIndex];
        for (const auto& source : track.sources)
        {
            if (!source.audible)
                continue;

            float sourceLeft = 0.0f;
            float sourceRight = 0.0f;
            for (const auto& clip : source.clips)
            {
                const auto relative = timelineSample - clip.startSample;
                if (relative < 0 || relative >= clip.lengthSamples)
                    continue;

                float clipLeft = 0.0f;
                float clipRight = 0.0f;
                if (readRenderClipSample(clip, relative, clipLeft, clipRight))
                {
                    sourceLeft += clipLeft;
                    sourceRight += clipRight;
                }
            }

            const auto leftPanGain = source.pan > 0.0f ? 1.0f - source.pan : 1.0f;
            const auto rightPanGain = source.pan < 0.0f ? 1.0f + source.pan : 1.0f;
            trackLeft += sourceLeft * source.volumeGain * leftPanGain;
            trackRight += sourceRight * source.volumeGain * rightPanGain;
        }

        routeSample(track,
                    RouteTap::preFader,
                    trackLeft,
                    trackRight);
        const auto pan = automatedPan(
            track.panAutomation,
            timelineSample,
            track.pan);
        prepareSingleChannelPan(
            trackLeft,
            trackRight,
            pan);
        const auto leftPanGain = pan > 0.0f ? 1.0f - pan : 1.0f;
        const auto rightPanGain = pan < 0.0f ? 1.0f + pan : 1.0f;
        const auto polarity = automatedSwitch(
            track.polarityAutomation,
            timelineSample,
            track.polarityInverted)
            ? -1.0f
            : 1.0f;
        const auto trackGain = automatedVolumeGain(
            track.volumeAutomation,
            timelineSample,
            track.volumeGain);
        const auto vcaGain = automatedVolumeGain(
            track.vcaAutomation,
            timelineSample,
            track.vcaGain);
        trackLeft *= trackGain
            * vcaGain
            * polarity
            * leftPanGain;
        trackRight *= trackGain
            * vcaGain
            * polarity
            * rightPanGain;
        const auto trackMuted = !track.audible
            || automatedSwitch(
                   track.muteAutomation,
                   timelineSample,
                   false);
        if (!trackMuted)
        {
            routeSample(track,
                        RouteTap::postFader,
                        trackLeft,
                        trackRight);
        }
        if (trackMuted)
            continue;
        if (track.destinationIndex >= 0)
        {
            const auto destination = static_cast<std::size_t>(
                track.destinationIndex);
            snapshot.offlineTrackLeft[destination] += trackLeft;
            snapshot.offlineTrackRight[destination] += trackRight;
        }
        else
        {
            masterLeft += trackLeft;
            masterRight += trackRight;
        }
    }

    if (automatedSwitch(
            snapshot.masterMuteAutomation,
            timelineSample,
            false))
        return;
    const auto masterGain = automatedVolumeGain(
        snapshot.masterVolumeAutomation,
        timelineSample,
        snapshot.masterGain)
        * (automatedSwitch(
               snapshot.masterPolarityAutomation,
               timelineSample,
               snapshot.masterPolarityInverted)
               ? -1.0f
               : 1.0f);
    const auto masterPan = automatedPan(
        snapshot.masterPanAutomation,
        timelineSample,
        snapshot.masterPan);
    prepareSingleChannelPan(
        masterLeft,
        masterRight,
        masterPan);
    const auto masterLeftGain = masterGain
        * (masterPan > 0.0f ? 1.0f - masterPan : 1.0f);
    const auto masterRightGain = masterGain
        * (masterPan < 0.0f ? 1.0f + masterPan : 1.0f);
    left += masterLeft * masterLeftGain;
    right += masterRight * masterRightGain;
}

void StudioAudioEngine::renderSourceBlock(RenderSource& source,
                                          std::int64_t timelineSample,
                                          int samples,
                                          bool loopEnabled,
                                          std::int64_t loopStartSample,
                                          std::int64_t loopEndSample) noexcept
{
    source.processingBuffer.clear(0, 0, samples);
    source.processingBuffer.clear(1, 0, samples);
    if (!source.audible)
        return;

    for (int sample = 0; sample < samples; ++sample)
    {
        auto position = timelineSample + sample;
        if (loopEnabled)
            position = wrapLoopPosition(
                position,
                loopStartSample,
                loopEndSample);
        float left = 0.0f;
        float right = 0.0f;
        for (const auto& clip : source.clips)
        {
            const auto relative = position - clip.startSample;
            if (relative < 0 || relative >= clip.lengthSamples)
                continue;

            float clipLeft = 0.0f;
            float clipRight = 0.0f;
            if (readRenderClipSample(clip, relative, clipLeft, clipRight))
            {
                left += clipLeft;
                right += clipRight;
            }
        }

        source.processingBuffer.setSample(0, sample, left);
        source.processingBuffer.setSample(1, sample, right);
    }

    applyTrackGainAndPan(source.processingBuffer,
                         samples,
                         source.volumeGain,
                         source.pan);
}

void StudioAudioEngine::addMidiClipEvents(
    RenderSnapshot::MidiTrack& track,
    std::int64_t timelineSample,
    int samples,
    juce::MidiBuffer& destination) noexcept
{
    if (samples <= 0 || track.events.empty())
        return;
    const auto endSample = timelineSample + samples;
    auto event = std::lower_bound(
        track.events.cbegin(),
        track.events.cend(),
        timelineSample,
        [](const auto& candidate, std::int64_t sample)
        {
            return candidate.sample < sample;
        });
    for (; event != track.events.cend() && event->sample < endSample; ++event)
    {
        const juce::MidiMessage message(
            event->data.data(),
            static_cast<int>(event->size),
            0.0);
        destination.addEvent(
            message,
            static_cast<int>(event->sample - timelineSample));
        trackActiveMidiMessage(track, message);
    }
}

void StudioAudioEngine::trackActiveMidiMessage(
    RenderSnapshot::MidiTrack& track,
    const juce::MidiMessage& message) noexcept
{
    const auto channel = message.getChannel();
    if (channel < 1 || channel > 16)
        return;
    const auto channelIndex = static_cast<std::size_t>(
        channel - 1);
    if (message.isNoteOn())
    {
        const auto note = message.getNoteNumber();
        if (note < 0 || note > 127)
            return;
        auto& active = track.activeScheduledState->notes[
            channelIndex * 128
            + static_cast<std::size_t>(note)];
        if (active < std::numeric_limits<std::uint16_t>::max())
            ++active;
    }
    else if (message.isNoteOff())
    {
        const auto note = message.getNoteNumber();
        if (note < 0 || note > 127)
            return;
        auto& active = track.activeScheduledState->notes[
            channelIndex * 128
            + static_cast<std::size_t>(note)];
        if (active > 0)
            --active;
    }
    else if (message.isSustainPedalOn())
    {
        track.activeScheduledState->sustainDown[channelIndex] =
            true;
    }
    else if (message.isSustainPedalOff())
    {
        track.activeScheduledState->sustainDown[channelIndex] =
            false;
    }
    else if (message.isAllNotesOff()
             || message.isAllSoundOff())
    {
        std::fill_n(
            track.activeScheduledState->notes.begin()
                + static_cast<std::ptrdiff_t>(
                    channelIndex * 128),
            128,
            std::uint16_t { 0 });
    }
    else if (message.isResetAllControllers())
    {
        track.activeScheduledState->sustainDown[channelIndex] =
            false;
    }
}

bool StudioAudioEngine::flushActiveMidiNotes(
    RenderSnapshot::MidiTrack& track,
    juce::MidiBuffer& destination,
    int sampleOffset) noexcept
{
    auto emitted = false;
    for (int channel = 1; channel <= 16; ++channel)
    {
        const auto channelIndex =
            static_cast<std::size_t>(channel - 1);
        auto channelActive =
            track.activeScheduledState
                ->sustainDown[channelIndex];
        const auto channelOffset =
            channelIndex * 128;
        for (int note = 0; note < 128; ++note)
        {
            auto& active = track.activeScheduledState->notes[
                channelOffset + static_cast<std::size_t>(note)];
            if (active == 0)
                continue;
            destination.addEvent(
                juce::MidiMessage::noteOff(channel, note),
                sampleOffset);
            active = 0;
            channelActive = true;
        }
        if (channelActive)
        {
            destination.addEvent(
                juce::MidiMessage::controllerEvent(channel, 64, 0),
                sampleOffset);
            destination.addEvent(
                juce::MidiMessage::allNotesOff(channel),
                sampleOffset);
            destination.addEvent(
                juce::MidiMessage::allSoundOff(channel),
                sampleOffset);
            track.activeScheduledState
                ->sustainDown[channelIndex] = false;
            emitted = true;
        }
    }
    return emitted;
}

bool StudioAudioEngine::readRenderClipSample(const RenderClip& clip,
                                             std::int64_t relativeSample,
                                             float& left,
                                             float& right) noexcept
{
    jassert(clip.samples != nullptr);
    const auto& samples = *clip.samples;
    const auto timelineOffsetSeconds = clip.timelineOffsetBaseSeconds
        + static_cast<double>(relativeSample) / clip.sampleRate;
    const auto sourceSample = clip.processing.sourceSecondsAt(
        timelineOffsetSeconds)
        * clip.sampleRate;
    if (sourceSample < 0.0
        || sourceSample >= static_cast<double>(samples.getNumSamples()))
        return false;

    const auto firstIndex = static_cast<int>(std::floor(sourceSample));
    const auto secondIndex = std::min(firstIndex + 1,
                                      samples.getNumSamples() - 1);
    const auto fraction = static_cast<float>(
        sourceSample - static_cast<double>(firstIndex));
    const auto preserveAttack = clip.processing.stretchMode == StretchMode::drums;
    const auto sampleChannel = [&samples, firstIndex, secondIndex, fraction](int channel)
    {
        const auto first = samples.getSample(channel, firstIndex);
        const auto second = samples.getSample(channel, secondIndex);
        return first + (second - first) * fraction;
    };
    const auto nearestIndex = fraction < 0.5f ? firstIndex : secondIndex;
    left = preserveAttack
        ? samples.getSample(0, nearestIndex)
        : sampleChannel(0);
    right = samples.getNumChannels() > 1
        ? preserveAttack
            ? samples.getSample(1, nearestIndex)
            : sampleChannel(1)
        : left;
    auto gain = clip.gain
        * clip.processing.envelopeGainAt(timelineOffsetSeconds);
    if (clip.processing.polarityInverted)
        gain = -gain;
    left *= gain;
    right *= gain;
    return true;
}

void StudioAudioEngine::applyTrackGainAndPan(juce::AudioBuffer<float>& buffer,
                                             int samples,
                                             float gain,
                                             float pan) noexcept
{
    if (std::abs(pan) >= 0.0001f)
    {
        constexpr auto silence = 1.0e-9f;
        const auto leftMagnitude =
            buffer.getMagnitude(0, 0, samples);
        const auto rightMagnitude =
            buffer.getMagnitude(1, 0, samples);
        if (rightMagnitude <= silence
            && leftMagnitude > silence)
            buffer.copyFrom(1, 0, buffer, 0, 0, samples);
        else if (leftMagnitude <= silence
                 && rightMagnitude > silence)
            buffer.copyFrom(0, 0, buffer, 1, 0, samples);
    }
    const auto leftGain = gain * (pan > 0.0f ? 1.0f - pan : 1.0f);
    const auto rightGain = gain * (pan < 0.0f ? 1.0f + pan : 1.0f);
    buffer.applyGain(0, 0, samples, leftGain);
    buffer.applyGain(1, 0, samples, rightGain);
}

int StudioAudioEngine::mergeDelayTransitionProgress(
    RenderSource::DelayCompensator& delay,
    int sourceFilter) noexcept
{
    if (delay.state == nullptr
        || !delay.transition.has_value())
        return 0;

    const auto destinationSlot =
        delay.transition->positionSlot;
    if (destinationSlot < 0 || destinationSlot >= 3)
    {
        jassertfalse;
        return 0;
    }
    const auto sourceMask =
        delay.state->transitionHandoffMasks[
            static_cast<std::size_t>(destinationSlot)].load(
            std::memory_order_acquire);
    if (sourceMask == 0
        || (sourceFilter >= 0
            && (sourceMask & (1 << sourceFilter)) == 0))
        return 0;

    auto destinationPosition =
        delay.state->transitionPositions[
            static_cast<std::size_t>(destinationSlot)].load(
            std::memory_order_relaxed);
    auto sourcePosition = destinationPosition;
    for (auto slot = 0; slot < 3; ++slot)
    {
        if ((sourceMask & (1 << slot)) == 0)
            continue;
        sourcePosition = std::max(
            sourcePosition,
            delay.state->transitionPositions[
                static_cast<std::size_t>(slot)].load(
                std::memory_order_acquire));
    }
    while (destinationPosition < sourcePosition
           && !delay.state->transitionPositions[
                   static_cast<std::size_t>(
                       destinationSlot)].compare_exchange_weak(
                   destinationPosition,
                   sourcePosition,
                   std::memory_order_acq_rel,
                   std::memory_order_relaxed))
    {
    }
    return sourceMask;
}

void StudioAudioEngine::mergeSnapshotTransitionHandoffs(
    RenderSnapshot& snapshot,
    int sourceFilter,
    int maximumSourceReaders) noexcept
{
    const auto merge = [this,
                        sourceFilter,
                        maximumSourceReaders](auto& delay)
    {
        const auto sourceMask =
            mergeDelayTransitionProgress(
                delay,
                sourceFilter);
        if (sourceMask == 0)
            return;

        auto clearMask = 0;
        for (auto slot = 0; slot < 3; ++slot)
        {
            const auto slotMask = 1 << slot;
            if ((sourceMask & slotMask) == 0
                || (sourceFilter >= 0
                    && slot != sourceFilter)
                || snapshotReaders[
                       static_cast<std::size_t>(slot)].load(
                       std::memory_order_seq_cst)
                    > maximumSourceReaders)
                continue;
            clearMask |= slotMask;
        }
        if (clearMask == 0)
            return;
        const auto destinationSlot =
            delay.transition->positionSlot;
        delay.state->transitionHandoffMasks[
            static_cast<std::size_t>(destinationSlot)].fetch_and(
            ~clearMask,
            std::memory_order_acq_rel);
    };

    for (auto& track : snapshot.tracks)
    {
        for (auto& source : track.sources)
            merge(source.compensation);
        merge(track.compensation);
        for (auto& route : track.routes)
            merge(route.compensation);
    }
    merge(snapshot.clickCompensation);
    for (auto& delay : snapshot.rackDelays)
        merge(delay.compensation);
}

void StudioAudioEngine::applyDelayCompensation(
    juce::AudioBuffer<float>& buffer,
    int samples,
    RenderSource::DelayCompensator& delay) noexcept
{
    if (delay.state == nullptr
        || delay.state->buffer.getNumSamples()
            <= delay.delaySamples)
        return;

    mergeDelayTransitionProgress(delay);
    for (int sample = 0; sample < samples; ++sample)
    {
        std::array<float, 2> input {
            buffer.getSample(0, sample),
            buffer.getSample(1, sample)
        };
        const auto readState = [&input](
            const RenderSource::DelayCompensator::State& state,
            int delaySamples,
            std::array<float, 2>& output)
        {
            const auto capacity = state.buffer.getNumSamples();
            auto readPosition =
                state.writePosition - delaySamples;
            if (readPosition < 0)
                readPosition += capacity;
            for (int channel = 0; channel < 2; ++channel)
            {
                output[static_cast<std::size_t>(channel)] =
                    delaySamples > 0
                    ? state.buffer.getSample(
                          channel,
                          readPosition)
                    : input[static_cast<std::size_t>(channel)];
            }
        };
        const auto writeState = [&input](
            RenderSource::DelayCompensator::State& state)
        {
            const auto capacity = state.buffer.getNumSamples();
            for (int channel = 0; channel < 2; ++channel)
            {
                state.buffer.setSample(
                    channel,
                    state.writePosition,
                    input[static_cast<std::size_t>(channel)]);
            }
            state.writePosition =
                (state.writePosition + 1) % capacity;
            state.samplesWritten.fetch_add(
                1,
                std::memory_order_release);
        };

        std::array<float, 2> output {};
        readState(*delay.state, delay.delaySamples, output);
        auto* transition = delay.transition.has_value()
            ? &*delay.transition
            : nullptr;
        if (transition != nullptr
            && (transition->positionSlot < 0
                || transition->positionSlot >= 3))
        {
            jassertfalse;
            transition = nullptr;
        }
        mergeDelayTransitionProgress(delay);
        const auto transitionPosition = transition != nullptr
            ? delay.state->transitionPositions[
                  static_cast<std::size_t>(
                      transition->positionSlot)].load(
                  std::memory_order_relaxed)
            : 0;
        const auto transitionSamples = transition != nullptr
            ? transition->warmupSamples
                + transition->fadeSamples
            : 0;
        if (transition != nullptr
            && transition->sourceState != nullptr
            && transitionPosition < transitionSamples)
        {
            std::array<float, 2> sourceOutput {};
            readState(
                *transition->sourceState,
                transition->sourceDelaySamples,
                sourceOutput);
            const auto mix =
                transitionPosition < transition->warmupSamples
                ? 0.0f
                : transition->fadeSamples <= 1
                ? 1.0f
                : static_cast<float>(
                      transitionPosition
                      - transition->warmupSamples)
                    / static_cast<float>(
                        transition->fadeSamples - 1);
            for (int channel = 0; channel < 2; ++channel)
            {
                const auto index =
                    static_cast<std::size_t>(channel);
                output[index] = sourceOutput[index]
                    + (output[index] - sourceOutput[index])
                        * mix;
            }
            if (transition->sourceState.get()
                != delay.state.get())
                writeState(*transition->sourceState);
            delay.state->transitionPositions[
                static_cast<std::size_t>(
                    transition->positionSlot)].fetch_add(
                1,
                std::memory_order_relaxed);
        }
        writeState(*delay.state);
        for (int channel = 0; channel < 2; ++channel)
            buffer.setSample(
                channel,
                sample,
                output[static_cast<std::size_t>(channel)]);
    }
}

#if defined(STUDIO_DUO_TESTING)
std::vector<int> StudioAudioEngine::parallelBranchDelaysForTesting() const
{
    const juce::ScopedLock lock(pluginRequestLock);
    std::vector<int> delays;
    for (const auto& delay : snapshots[static_cast<std::size_t>(
             activeSnapshot.load(std::memory_order_acquire))].rackDelays)
        delays.push_back(delay.compensation.delaySamples);
    return delays;
}

void StudioAudioEngine::recordMidiEventsForTesting(
    std::uint64_t key,
    const juce::MidiBuffer& midi) noexcept
{
    auto next = std::min(
        testingMidiEventCount.load(std::memory_order_relaxed),
        testingMidiEvents.size());
    for (const auto metadata : midi)
    {
        if (next >= testingMidiEvents.size())
            break;
        const auto& message = metadata.getMessage();
        const auto size = message.getRawDataSize();
        if (size < 1 || size > 3)
            continue;
        auto& event = testingMidiEvents[next++];
        event.runtimeKey = key;
        event.samplePosition = metadata.samplePosition;
        event.size = static_cast<std::uint8_t>(size);
        std::copy_n(
            message.getRawData(),
            size,
            event.data.begin());
    }
    testingMidiEventCount.store(next, std::memory_order_release);
}
#endif

void StudioAudioEngine::processRuntimeChain(std::uint64_t key,
                                            juce::AudioBuffer<float>& buffer,
                                            const std::vector<RenderTrack::SidechainInput>*
                                                sidechains,
                                            const std::vector<RenderSource::PluginAutomation>*
                                                automation,
                                            std::int64_t timelineSample,
                                            juce::MidiBuffer* midi,
                                            std::vector<RenderTrack::Route>*
                                                outputRoutes) noexcept
{
    if (key == 0)
        return;
#if defined(STUDIO_DUO_TESTING)
    if (midi != nullptr)
        recordMidiEventsForTesting(key, *midi);
#endif

    const auto readingIndex = readingPluginRuntime.load(std::memory_order_acquire);
    const auto runtimeIndex = readingIndex >= 0
        ? readingIndex
        : activePluginRuntime.load(std::memory_order_acquire);
    auto& graph = pluginRuntimeGraphs[static_cast<std::size_t>(runtimeIndex)];

    const auto track = std::find_if(graph.tracks.begin(), graph.tracks.end(), [key](const auto& candidate)
    {
        return candidate.key == key;
    });
    const auto readingSnapshotIndex = readingSnapshot.load(std::memory_order_acquire);
    const auto snapshotIndex = readingSnapshotIndex >= 0
        ? readingSnapshotIndex : activeSnapshot.load(std::memory_order_acquire);
    auto& rackDelays = snapshots[static_cast<std::size_t>(snapshotIndex)].rackDelays;
    if (track != graph.tracks.end())
    {
        const auto transport = pluginTransportAt(snapshots[static_cast<std::size_t>(snapshotIndex)],
            timelineSample, playing.load(std::memory_order_relaxed),
            isRecording() || midiRecordingActive.load(std::memory_order_relaxed));
        for (auto& node : track->roots)
            processRackNode(node, *track, buffer, midi, sidechains, automation,
                            timelineSample, outputRoutes, rackDelays, transport);
    }
}

void StudioAudioEngine::processRuntimeInsert(
    InsertRuntime& insert, juce::AudioBuffer<float>& buffer, juce::MidiBuffer* midi,
    const std::vector<RenderTrack::SidechainInput>* sidechains,
    const std::vector<RenderSource::PluginAutomation>* automation,
    std::int64_t timelineSample, std::vector<RenderTrack::Route>* outputRoutes,
    const PluginTransport& transport) noexcept
{
            insert.transport = transport;
            auto& runtimeMidi = midi != nullptr
                ? *midi
                : insert.midi;
            if (midi == nullptr)
                runtimeMidi.clear();
            const juce::AudioBuffer<float>* sidechain = nullptr;
            if (sidechains != nullptr)
            {
                const auto input = std::find_if(
                    sidechains->cbegin(),
                    sidechains->cend(),
                    [&insert](const auto& candidate)
                    {
                        return candidate.insertId == insert.insertId;
                    });
                if (input != sidechains->cend())
                    sidechain = &input->buffer;
            }

            insert.parameterEventCount = 0;
            if (automation != nullptr)
            {
                const auto addEvent = [this, &insert](
                                          int parameterIndex,
                                          int sampleOffset,
                                          double value,
                                          int rampEndOffset,
                                          double rampEndValue,
                                          bool ramp)
                {
                    if (parameterIndex < 0
                        || insert.parameterEventCount
                            >= PluginBridgeSharedState::maxParameterEvents)
                    {
                        pluginAutomationEventsDropped.fetch_add(
                            1,
                            std::memory_order_relaxed);
                        return;
                    }
                    auto& event = insert.parameterEvents[
                        static_cast<std::size_t>(
                            insert.parameterEventCount++)];
                    event.parameterIndex = static_cast<std::uint32_t>(
                        parameterIndex);
                    event.sampleOffset = static_cast<std::uint32_t>(
                        sampleOffset);
                    event.value = static_cast<float>(
                        juce::jlimit(0.0, 1.0, value));
                    event.flags = ramp
                        ? PluginBridgeParameterEvent::rampFlag
                        : 0;
                    event.rampEndOffset =
                        static_cast<std::uint32_t>(
                            std::max(sampleOffset, rampEndOffset));
                    event.rampEndValue = static_cast<float>(
                        juce::jlimit(0.0, 1.0, rampEndValue));
                };
                for (const auto& lane : *automation)
                {
                    if (lane.insertId != insert.insertId)
                        continue;
                    const auto parameterIndex =
                        lane.resolvedParameterIndex();
                    if (lane.lane.interpolation
                        == AutomationInterpolation::linear)
                    {
                        auto segmentStart = 0;
                        const auto addSegment = [&](int segmentEnd)
                        {
                            if (segmentEnd <= segmentStart)
                                return;
                            addEvent(
                                parameterIndex,
                                segmentStart,
                                lane.lane.valueAt(
                                    timelineSample + segmentStart),
                                segmentEnd,
                                lane.lane.valueAt(
                                    timelineSample + segmentEnd),
                                true);
                            segmentStart = segmentEnd;
                        };
                        const auto blockEnd =
                            timelineSample + buffer.getNumSamples();
                        for (const auto& point : lane.lane.points)
                        {
                            if (point.sample <= timelineSample
                                || point.sample >= blockEnd)
                                continue;
                            addSegment(static_cast<int>(
                                point.sample - timelineSample));
                        }
                        addSegment(buffer.getNumSamples());
                    }
                    else
                    {
                        addEvent(parameterIndex,
                                 0,
                                 lane.lane.valueAt(timelineSample),
                                 0,
                                 lane.lane.valueAt(timelineSample),
                                 false);
                        const auto blockEnd =
                            timelineSample + buffer.getNumSamples();
                        for (const auto& point : lane.lane.points)
                        {
                            if (point.sample <= timelineSample
                                || point.sample >= blockEnd)
                                continue;
                            addEvent(
                                parameterIndex,
                                static_cast<int>(
                                    point.sample - timelineSample),
                                point.value + lane.lane.trimOffset,
                                static_cast<int>(
                                    point.sample - timelineSample),
                                point.value + lane.lane.trimOffset,
                                false);
                        }
                    }
                }
                std::sort(
                    insert.parameterEvents.begin(),
                    insert.parameterEvents.begin()
                        + insert.parameterEventCount,
                    [](const auto& left, const auto& right)
                    {
                        return left.sampleOffset == right.sampleOffset
                            ? left.parameterIndex < right.parameterIndex
                            : left.sampleOffset < right.sampleOffset;
                    });
            }

            if (insert.bridge != nullptr && insert.bridge->isReady())
            {
                insert.bridge->setTransport(transport);
                const auto before = insert.bridge->lateBlockCount();
                insert.bridge->processBlock(
                    buffer,
                    runtimeMidi,
                    sidechain,
                    std::span<const PluginBridgeParameterEvent>(
                        insert.parameterEvents.data(),
                        static_cast<std::size_t>(
                            insert.parameterEventCount)),
                    insert.bridgeOutputBuffer.getNumChannels() > 0 ? &insert.bridgeOutputBuffer : nullptr);
                if (outputRoutes != nullptr && insert.bridgeOutputBuffer.getNumChannels() > 0)
                {
                    const auto& buses = insert.bridge->outputBuses();
                    for (auto& route : *outputRoutes)
                    {
                        if (route.sourceInsertId != insert.insertId || route.sourceBusIndex <= 0
                            || route.sourceBusIndex >= static_cast<int>(buses.size()))
                            continue;
                        const auto& bus = buses[static_cast<std::size_t>(route.sourceBusIndex)];
                        if (bus.bufferChannelOffset < 0 || bus.channels <= 0)
                            continue;
                        for (int channel = 0; channel < 2; ++channel)
                            route.processingBuffer.copyFrom(channel, 0, insert.bridgeOutputBuffer,
                                bus.bufferChannelOffset + std::min(channel, bus.channels - 1), 0, buffer.getNumSamples());
                        route.processingBuffer.applyGain(0, buffer.getNumSamples(), insert.routedOutputGain);
                    }
                }
                const auto after = insert.bridge->lateBlockCount();
                if (after > before)
                    pluginLateBlocks.fetch_add(after - before, std::memory_order_relaxed);
            }
            else if (insert.inProcess != nullptr)
            {
                if (insert.parameterEventCount == 0)
                {
                    processInProcessRuntime(
                        insert,
                        buffer,
                        sidechain,
                        runtimeMidi,
                        0,
                        {},
                        outputRoutes,
                        0);
                    return;
                }
                const auto events =
                    std::span<const PluginBridgeParameterEvent>(
                        insert.parameterEvents.data(),
                        static_cast<std::size_t>(
                            insert.parameterEventCount));
                if (processInProcessRuntime(
                        insert,
                        buffer,
                        sidechain,
                        runtimeMidi,
                        0,
                        events,
                        outputRoutes,
                        0))
                {
                    return;
                }

                auto& boundaries = insert.automationBoundaries;
                boundaries.clear();
                boundaries.push_back(0);
                boundaries.push_back(buffer.getNumSamples());
                auto automationStride = buffer.getNumSamples();
                for (int eventIndex = 0;
                     eventIndex < insert.parameterEventCount;
                     ++eventIndex)
                {
                    const auto& event = insert.parameterEvents[
                        static_cast<std::size_t>(eventIndex)];
                    const auto start = std::min(
                        buffer.getNumSamples(),
                        static_cast<int>(event.sampleOffset));
                    boundaries.push_back(start);
                    if ((event.flags
                         & PluginBridgeParameterEvent::rampFlag)
                        != 0)
                    {
                        const auto end = std::min(
                            buffer.getNumSamples(),
                            static_cast<int>(event.rampEndOffset));
                        boundaries.push_back(end);
                        const auto span = std::max(1, end - start);
                        const auto delta = std::abs(
                            event.rampEndValue - event.value);
                        const auto toleranceStride = delta > 0.0f
                            ? static_cast<int>(std::floor(
                                  0.002f
                                  * static_cast<float>(span)
                                  / delta))
                            : span;
                        if (span >= 8)
                        {
                            automationStride = std::min(
                                automationStride,
                                std::clamp(
                                    std::max(1, toleranceStride),
                                    8,
                                    span));
                        }
                    }
                }
                if (automationStride < buffer.getNumSamples())
                {
                    for (auto offset = automationStride;
                         offset < buffer.getNumSamples();
                         offset += automationStride)
                        boundaries.push_back(offset);
                }
                std::sort(boundaries.begin(), boundaries.end());
                boundaries.erase(
                    std::unique(boundaries.begin(), boundaries.end()),
                    boundaries.end());
                insert.midiInput.clear();
                insert.midiInput.addEvents(
                    runtimeMidi,
                    0,
                    buffer.getNumSamples(),
                    0);
                runtimeMidi.clear();
                for (std::size_t boundary = 0;
                     boundary + 1 < boundaries.size();
                     ++boundary)
                {
                    const auto offset = boundaries[boundary];
                    const auto next = boundaries[boundary + 1];
                    auto& parameters =
                        insert.inProcess->getParameters();
                    for (int eventIndex = 0;
                         eventIndex < insert.parameterEventCount;
                         ++eventIndex)
                    {
                        const auto& event = insert.parameterEvents[
                            static_cast<std::size_t>(eventIndex)];
                        if (event.parameterIndex
                            >= static_cast<std::uint32_t>(
                                parameters.size()))
                        {
                            continue;
                        }
                        const auto start = static_cast<int>(
                            event.sampleOffset);
                        const auto end = static_cast<int>(
                            event.rampEndOffset);
                        if ((event.flags
                             & PluginBridgeParameterEvent::rampFlag)
                            != 0
                            && offset >= start
                            && offset <= end
                            && end > start)
                        {
                            const auto progress = static_cast<float>(
                                offset - start)
                                / static_cast<float>(end - start);
                            parameters[static_cast<int>(
                                event.parameterIndex)]
                                ->setValue(
                                    event.value
                                    + (event.rampEndValue
                                       - event.value)
                                        * progress);
                        }
                        else if (offset == start)
                        {
                            parameters[static_cast<int>(
                                event.parameterIndex)]
                                ->setValue(event.value);
                        }
                    }
                    juce::AudioBuffer<float> segment(
                        buffer.getArrayOfWritePointers(),
                        buffer.getNumChannels(),
                        offset,
                        next - offset);
                    insert.midiSegment.clear();
                    insert.midiSegment.addEvents(
                        insert.midiInput,
                        offset,
                        next - offset,
                        -offset);
                    processInProcessRuntime(
                        insert,
                        segment,
                        sidechain,
                        insert.midiSegment,
                        offset,
                        {},
                        outputRoutes,
                        offset);
                    runtimeMidi.addEvents(
                        insert.midiSegment,
                        0,
                        next - offset,
                        offset);
                }
            }
            else
            {
                applyDelayCompensation(buffer,
                                       buffer.getNumSamples(),
                                       insert.failureDelay);
            }
}

void StudioAudioEngine::mergeRackMidi(juce::MidiBuffer& destination,
                                      const juce::MidiBuffer& source) noexcept
{
    for (const auto event : source)
    {
        const auto duplicate = std::any_of(
            destination.cbegin(), destination.cend(),
            [&event](const auto& existing)
            {
                return existing.samplePosition == event.samplePosition
                    && existing.numBytes == event.numBytes
                    && std::equal(event.data, event.data + event.numBytes, existing.data);
            });
        if (duplicate)
            continue;
        if (destination.data.size() + event.numBytes + 8
            > PluginBridgeSharedState::maxMidiBytes)
        {
            pluginRackMidiEventsDropped.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (!destination.addEvent(event.data, event.numBytes, event.samplePosition))
            pluginRackMidiEventsDropped.fetch_add(1, std::memory_order_relaxed);
    }
}

void StudioAudioEngine::processRackNode(
    RackRuntimeNode& node, TrackRuntime& track, juce::AudioBuffer<float>& buffer,
    juce::MidiBuffer* midi, const std::vector<RenderTrack::SidechainInput>* sidechains,
    const std::vector<RenderSource::PluginAutomation>* automation,
    std::int64_t timelineSample, std::vector<RenderTrack::Route>* outputRoutes,
    std::vector<RenderSnapshot::RackDelay>& rackDelays, const PluginTransport& transport) noexcept
{
    if (node.bypassed)
        return;
    if (node.kind == PluginInsertKind::plugin)
    {
        if (node.insertIndex >= 0)
            processRuntimeInsert(track.inserts[static_cast<std::size_t>(node.insertIndex)],
                                 buffer, midi, sidechains, automation, timelineSample, outputRoutes, transport);
    }
    else if (node.kind == PluginInsertKind::serialRack)
    {
        for (auto& child : node.children)
            processRackNode(child, track, buffer, midi, sidechains, automation,
                            timelineSample, outputRoutes, rackDelays, transport);
    }
    else
    {
        const auto samples = buffer.getNumSamples();
        node.mixBuffer.clear(0, samples);
        node.mixMidi.clear();
        for (auto& branch : node.children)
        {
            for (int channel = 0; channel < buffer.getNumChannels(); ++channel)
                branch.branchBuffer.copyFrom(channel, 0, buffer, channel, 0, samples);
            juce::AudioBuffer<float> branchView(
                branch.branchBuffer.getArrayOfWritePointers(), buffer.getNumChannels(), samples);
            branch.branchMidi.clear();
            if (midi != nullptr)
                mergeRackMidi(branch.branchMidi, *midi);
            processRackNode(branch, track, branchView,
                            midi != nullptr ? &branch.branchMidi : nullptr,
                            sidechains, automation, timelineSample, outputRoutes, rackDelays, transport);
            const auto delay = std::find_if(rackDelays.begin(), rackDelays.end(),
                [&track, &branch](const auto& candidate)
                { return candidate.runtimeKey == track.key && candidate.insertId == branch.insertId; });
            if (delay != rackDelays.end())
                applyDelayCompensation(branchView, samples, delay->compensation);
            for (int channel = 0; channel < buffer.getNumChannels(); ++channel)
                node.mixBuffer.addFrom(channel, 0, branchView, channel, 0, samples);
            if (midi != nullptr)
                mergeRackMidi(node.mixMidi, branch.branchMidi);
        }
        for (int channel = 0; channel < buffer.getNumChannels(); ++channel)
            buffer.copyFrom(channel, 0, node.mixBuffer, channel, 0, samples);
        if (midi != nullptr)
        {
            midi->clear();
            mergeRackMidi(*midi, node.mixMidi);
        }
    }
    buffer.applyGain(node.gain);
}

bool StudioAudioEngine::processInProcessRuntime(
    InsertRuntime& insert,
    juce::AudioBuffer<float>& buffer,
    const juce::AudioBuffer<float>* sidechain,
    juce::MidiBuffer& midi,
    int sidechainSampleOffset,
    std::span<const PluginBridgeParameterEvent> automation,
    std::vector<RenderTrack::Route>* outputRoutes,
    int outputSampleOffset) noexcept
{
    auto& processor = *insert.inProcess;
    if (auto* playHead = dynamic_cast<PluginHostPlayHead*>(processor.getPlayHead()))
        playHead->setTransport(insert.transport.advanced(sidechainSampleOffset));
    auto* automationTarget =
        dynamic_cast<SampleAccurateAutomationTarget*>(&processor);
    if (!automation.empty() && automationTarget == nullptr)
        return false;
    const auto mainChannels = processor.getBusCount(true) > 0
        ? processor.getChannelCountOfBus(true, 0)
        : processor.getTotalNumInputChannels();
    const auto outputChannels = processor.getBusCount(false) > 0
        ? processor.getChannelCountOfBus(false, 0)
        : processor.getTotalNumOutputChannels();
    const auto useScratch = processor.getTotalNumInputChannels()
            > buffer.getNumChannels()
        || processor.getTotalNumOutputChannels()
            > buffer.getNumChannels()
        || outputChannels != buffer.getNumChannels()
        || (sidechain != nullptr && processor.getBusCount(true) > 1);
    if (!useScratch)
    {
        if (automationTarget != nullptr && !automation.empty())
        {
            if (!automationTarget
                     ->processBlockWithAutomationOrFallback(
                         buffer,
                         midi,
                         automation))
                return false;
        }
        else
            processor.processBlock(buffer, midi);
        return true;
    }

    auto& scratch = insert.inProcessBuffer;
    scratch.clear(0, buffer.getNumSamples());
    for (int channel = 0;
         channel < std::min(mainChannels, buffer.getNumChannels());
         ++channel)
    {
        const auto destination =
            processor.getChannelIndexInProcessBlockBuffer(
                true,
                0,
                channel);
        scratch.copyFrom(destination,
                         0,
                         buffer,
                         channel,
                         0,
                         buffer.getNumSamples());
    }
    if (sidechain != nullptr && processor.getBusCount(true) > 1)
    {
        const auto sidechainChannels =
            processor.getChannelCountOfBus(true, 1);
        for (int channel = 0;
             channel
                 < std::min(sidechainChannels,
                            sidechain->getNumChannels());
             ++channel)
        {
            const auto destination =
                processor.getChannelIndexInProcessBlockBuffer(
                    true,
                    1,
                    channel);
            scratch.copyFrom(destination,
                             0,
                             *sidechain,
                             channel,
                             sidechainSampleOffset,
                             buffer.getNumSamples());
        }
    }
    juce::AudioBuffer<float> scratchView(
        scratch.getArrayOfWritePointers(),
        scratch.getNumChannels(),
        buffer.getNumSamples());
    if (automationTarget != nullptr && !automation.empty())
    {
        if (!automationTarget
                 ->processBlockWithAutomationOrFallback(
                     scratchView,
                     midi,
                     automation))
            return false;
    }
    else
        processor.processBlock(scratchView, midi);
    if (outputRoutes != nullptr)
    {
        for (auto& route : *outputRoutes)
        {
            if (route.sourceInsertId != insert.insertId
                || route.sourceBusIndex <= 0
                || route.sourceBusIndex
                    >= processor.getBusCount(false))
                continue;
            const auto channels = processor.getChannelCountOfBus(
                false,
                route.sourceBusIndex);
            for (int channel = 0; channel < 2; ++channel)
            {
                if (channels <= 0)
                    continue;
                const auto sourceChannel =
                    processor.getChannelIndexInProcessBlockBuffer(
                        false,
                        route.sourceBusIndex,
                        std::min(channel, channels - 1));
                route.processingBuffer.copyFrom(
                    channel,
                    outputSampleOffset,
                    scratch,
                    sourceChannel,
                    0,
                    buffer.getNumSamples());
            }
            route.processingBuffer.applyGain(outputSampleOffset, buffer.getNumSamples(), insert.routedOutputGain);
        }
    }
    for (int channel = 0; channel < buffer.getNumChannels(); ++channel)
    {
        const auto outputChannel =
            PluginBridgeProtocol::outputSourceChannel(
                outputChannels,
                channel);
        if (outputChannel >= 0)
        {
            const auto source =
                processor.getChannelIndexInProcessBlockBuffer(
                    false,
                    0,
                    outputChannel);
            buffer.copyFrom(channel,
                            0,
                            scratch,
                            source,
                            0,
                            buffer.getNumSamples());
        }
        else
        {
            buffer.clear(channel, 0, buffer.getNumSamples());
        }
    }
    return true;
}

double StudioAudioEngine::tempoAt(const RenderSnapshot& snapshot,
                                  double seconds) noexcept
{
    if (snapshot.tempoChanges.empty())
        return snapshot.tempo;

    const auto position = std::max(0.0, seconds);
    if (position < snapshot.tempoChanges.front().timeSeconds)
        return snapshot.tempo;
    auto index = std::size_t { 0 };
    while (index + 1 < snapshot.tempoChanges.size()
           && snapshot.tempoChanges[index + 1].timeSeconds <= position)
        ++index;

    const auto& current = snapshot.tempoChanges[index];
    if (!current.rampToNext || index + 1 >= snapshot.tempoChanges.size())
        return current.bpm;

    const auto& next = snapshot.tempoChanges[index + 1];
    const auto duration = next.timeSeconds - current.timeSeconds;
    if (duration <= 0.0)
        return next.bpm;
    const auto progress = juce::jlimit(0.0,
                                       1.0,
                                       (position - current.timeSeconds) / duration);
    return current.bpm + (next.bpm - current.bpm) * progress;
}

double StudioAudioEngine::beatsAt(const RenderSnapshot& snapshot,
                                  double seconds) noexcept
{
    const auto target = std::max(0.0, seconds);
    if (snapshot.tempoChanges.empty())
        return target * snapshot.tempo / 60.0;

    auto beats = 0.0;
    if (snapshot.tempoChanges.front().timeSeconds > 0.0)
    {
        const auto initialEnd = std::min(target,
                                         snapshot.tempoChanges.front().timeSeconds);
        beats += initialEnd * snapshot.tempo / 60.0;
        if (target <= snapshot.tempoChanges.front().timeSeconds)
            return beats;
    }

    for (std::size_t index = 0; index < snapshot.tempoChanges.size(); ++index)
    {
        const auto& current = snapshot.tempoChanges[index];
        if (target <= current.timeSeconds)
            return beats;
        const auto segmentEnd = index + 1 < snapshot.tempoChanges.size()
            ? snapshot.tempoChanges[index + 1].timeSeconds
            : target;
        const auto end = std::min(target, segmentEnd);
        if (end <= current.timeSeconds)
            continue;

        const auto elapsed = end - current.timeSeconds;
        if (current.rampToNext && index + 1 < snapshot.tempoChanges.size())
        {
            const auto duration = snapshot.tempoChanges[index + 1].timeSeconds
                - current.timeSeconds;
            const auto slope = duration > 0.0
                ? (snapshot.tempoChanges[index + 1].bpm - current.bpm) / duration
                : 0.0;
            beats += (current.bpm * elapsed + 0.5 * slope * elapsed * elapsed) / 60.0;
        }
        else
        {
            beats += current.bpm * elapsed / 60.0;
        }

        if (target <= segmentEnd)
            return beats;
    }
    return beats;
}

PluginTransport StudioAudioEngine::pluginTransportAt(
    const RenderSnapshot& snapshot, std::int64_t sample, bool running, bool recording) noexcept
{
    PluginTransport result;
    result.samples = sample;
    result.sampleRate = snapshot.sampleRate;
    result.seconds = static_cast<double>(sample) / snapshot.sampleRate;
    result.bpm = tempoAt(snapshot, result.seconds);
    result.ppq = sample >= 0 ? beatsAt(snapshot, result.seconds) : result.seconds * result.bpm / 60.0;
    auto meter = RenderSnapshot::ClockMeterChange {
        0.0, snapshot.timeSignatureNumerator, snapshot.timeSignatureDenominator
    };
    auto completedBars = std::int64_t { 0 };
    for (const auto& change : snapshot.meterChanges)
    {
        if (change.timeSeconds <= meter.timeSeconds + 0.0000001)
        {
            meter = change;
            continue;
        }
        if (change.timeSeconds > result.seconds)
            break;
        const auto quarterBeats = beatsAt(snapshot, change.timeSeconds) - beatsAt(snapshot, meter.timeSeconds);
        const auto length = static_cast<double>(meter.numerator) * 4.0 / meter.denominator;
        completedBars += static_cast<std::int64_t>(std::ceil(quarterBeats / length - 0.0000001));
        meter = change;
    }
    result.numerator = static_cast<std::uint64_t>(meter.numerator);
    result.denominator = static_cast<std::uint64_t>(meter.denominator);
    const auto meterStart = beatsAt(snapshot, meter.timeSeconds);
    const auto barLength = static_cast<double>(meter.numerator) * 4.0 / meter.denominator;
    const auto within = static_cast<std::int64_t>(std::floor((result.ppq - meterStart) / barLength));
    result.barCount = completedBars + within;
    result.barStartPpq = meterStart + static_cast<double>(within) * barLength;
    result.loopStartSeconds = static_cast<double>(snapshot.loopStartSample) / snapshot.sampleRate;
    result.loopEndSeconds = static_cast<double>(snapshot.loopEndSample) / snapshot.sampleRate;
    result.loopStartPpq = beatsAt(snapshot, result.loopStartSeconds);
    result.loopEndPpq = beatsAt(snapshot, result.loopEndSeconds);
    result.flags = PluginTransport::valid | (running ? PluginTransport::playing : 0)
        | (running && recording ? PluginTransport::recording : 0)
        | (snapshot.loopEnabled ? PluginTransport::looping : 0);
    const auto next = std::upper_bound(snapshot.tempoChanges.begin(), snapshot.tempoChanges.end(), result.seconds,
        [](double seconds, const auto& change) { return seconds < change.timeSeconds; });
    if (next != snapshot.tempoChanges.begin() && next != snapshot.tempoChanges.end())
    {
        const auto& current = *std::prev(next);
        const auto duration = next->timeSeconds - current.timeSeconds;
        if (current.rampToNext && duration > 0.0)
            result.bpmIncrementPerSample = (next->bpm - current.bpm) / duration / snapshot.sampleRate;
    }
    return result;
}

StudioAudioEngine::RenderSnapshot::ClockMeterChange StudioAudioEngine::meterAt(
    const RenderSnapshot& snapshot, double seconds) noexcept
{
    auto current = RenderSnapshot::ClockMeterChange {
        0.0, snapshot.timeSignatureNumerator, snapshot.timeSignatureDenominator
    };
    for (const auto& change : snapshot.meterChanges)
    {
        if (change.timeSeconds > seconds)
            break;
        current = change;
    }
    return current;
}

void StudioAudioEngine::addMetronome(const RenderSnapshot& snapshot,
                                     std::int64_t timelineSample,
                                     float& left,
                                     float& right) noexcept
{
    const auto seconds = static_cast<double>(timelineSample) / snapshot.sampleRate;
    const auto nextClick = std::upper_bound(
        snapshot.clickChanges.cbegin(), snapshot.clickChanges.cend(), seconds,
        [](double position, const auto& change) { return position < change.timeSeconds; });
    const auto* settings = nextClick != snapshot.clickChanges.cbegin()
        ? &*(nextClick - 1) : nullptr;
    if (settings != nullptr && !settings->enabled)
        return;
    const auto meter = meterAt(snapshot, seconds);
    const auto quarterBeats = beatsAt(snapshot, seconds);
    const auto meterStartQuarterBeats = beatsAt(snapshot, meter.timeSeconds);
    const auto metricBeats = (quarterBeats - meterStartQuarterBeats)
        * static_cast<double>(meter.denominator)
        / 4.0;
    const auto subdivision = settings != nullptr
        ? settings->subdivision : std::max(1, snapshot.metronomeSubdivision);
    const auto clickPosition = metricBeats * static_cast<double>(subdivision);
    const auto clickIndex = static_cast<std::int64_t>(std::floor(clickPosition + 0.0000001));
    const auto clickProgress = clickPosition - static_cast<double>(clickIndex);
    const auto secondsPerMetricBeat = 60.0
        / tempoAt(snapshot, seconds)
        * 4.0
        / static_cast<double>(meter.denominator);
    const auto clickPositionSeconds = clickProgress
        * secondsPerMetricBeat
        / static_cast<double>(subdivision);
    constexpr auto clickDurationSeconds = 0.018;
    if (clickPositionSeconds < 0.0 || clickPositionSeconds >= clickDurationSeconds)
        return;

    const auto clicksPerBar = std::max(1, meter.numerator * subdivision);
    const auto beat = static_cast<unsigned int>((clickIndex % clicksPerBar) / subdivision);
    const auto accentMask = settings != nullptr ? settings->accentMask : std::uint32_t { 1 };
    const auto accent = clickIndex % subdivision == 0
        && (accentMask & (std::uint32_t { 1 } << beat)) != 0;
    const auto frequency = accent ? 1760.0 : 1320.0;
    const auto envelope = static_cast<float>(
        1.0 - clickPositionSeconds / clickDurationSeconds);
    const auto level = settings != nullptr
        ? (accent ? settings->accentLevel : settings->level)
        : (accent ? snapshot.metronomeAccentLevel : snapshot.metronomeLevel);
    const auto click = static_cast<float>(std::sin(juce::MathConstants<double>::twoPi
                                                   * frequency
                                                   * clickPositionSeconds))
        * envelope
        * 0.18f
        * level;
    left += click;
    right += click;
}

int StudioAudioEngine::chooseWritableSnapshot() const noexcept
{
    for (;;)
    {
        const auto pair =
            activeRenderPair.load(std::memory_order_acquire);
        const auto active =
            static_cast<int>((pair >> 2) & 0x3);
        for (int index = 0;
             index < static_cast<int>(snapshots.size());
             ++index)
        {
            if (index != active
                && snapshotReaders[
                       static_cast<std::size_t>(index)].load(
                       std::memory_order_seq_cst)
                    == 0)
                return index;
        }
        juce::Thread::sleep(1);
    }
}

int StudioAudioEngine::meterSlotFor(const juce::String& trackId)
{
    const juce::ScopedLock lock(meterLock);
    for (std::size_t index = 0; index < meterSlots.size(); ++index)
        if (meterSlots[index].trackId == trackId)
            return static_cast<int>(index);
    for (std::size_t index = 0; index < meterSlots.size(); ++index)
    {
        if (meterSlots[index].trackId.isNotEmpty())
            continue;
        meterSlots[index].trackId = trackId;
        meterSlots[index].runtimeKey.store(runtimeKey(trackId), std::memory_order_release);
        return static_cast<int>(index);
    }
    return -1;
}

void StudioAudioEngine::closeInProcessEditorsAsync()
{
    const auto* manager =
        juce::MessageManager::getInstanceWithoutCreating();
    if (manager == nullptr)
    {
        const juce::ScopedLock editorGuard(editorLock);
        editorSessions.clear();
        return;
    }
    if (manager->isThisTheMessageThread())
    {
        closeInProcessEditors();
        return;
    }
    const auto alive = editorCallbacksAlive;
    juce::MessageManager::callAsync(
        [this, alive]
        {
            if (alive->load(std::memory_order_acquire))
                closeInProcessEditors();
        });
}

void StudioAudioEngine::closeInProcessEditors()
{
    const auto clear = [this]
    {
        const juce::ScopedLock editorGuard(editorLock);
        editorSessions.clear();
    };
    const auto* manager =
        juce::MessageManager::getInstanceWithoutCreating();
    if (manager == nullptr || manager->isThisTheMessageThread())
    {
        clear();
        return;
    }

    const juce::MessageManagerLock messageLock;
    if (messageLock.lockWasGained())
        clear();
    else
        logError(
            "plugin.editor",
            "Could not acquire the message thread for cleanup.");
}

bool StudioAudioEngine::closeInProcessEditorsBeforeRuntimeChange()
{
    const auto* manager =
        juce::MessageManager::getInstanceWithoutCreating();
    if (manager == nullptr || manager->isThisTheMessageThread())
    {
        closeInProcessEditors();
        return true;
    }

    struct CloseState
    {
        std::mutex mutex;
        std::condition_variable condition;
        bool completed = false;
    };
    const auto state = std::make_shared<CloseState>();
    const auto alive = editorCallbacksAlive;
    if (!juce::MessageManager::callAsync(
            [this, alive, state]
            {
                if (alive->load(std::memory_order_acquire))
                    closeInProcessEditors();
                {
                    const std::lock_guard stateGuard(state->mutex);
                    state->completed = true;
                }
                state->condition.notify_one();
            }))
    {
        return false;
    }

    std::unique_lock stateLock(state->mutex);
    while (!state->completed)
    {
        if (shuttingDown.load(std::memory_order_acquire))
            return false;
        state->condition.wait_for(
            stateLock,
            std::chrono::milliseconds(5));
    }
    return true;
}

void StudioAudioEngine::resumePendingPluginRuntime()
{
    if (shuttingDown.load(std::memory_order_acquire))
        return;
    auto startBuilder = false;
    {
        const juce::ScopedLock lock(pluginRequestLock);
        if (hasPendingPluginRequest && !pluginBuilderRunning)
        {
            pluginBuilderRunning = true;
            startBuilder = true;
        }
    }
    if (startBuilder)
        pluginRuntimeBuilder.addJob(
            [this] { runPluginRuntimeBuilder(); });
}

bool StudioAudioEngine::beginPluginControlOperation() noexcept
{
    if (exclusiveAudioOperation.load(std::memory_order_acquire) == 2)
        return false;
    pluginControlOperationsInFlight.fetch_add(
        1,
        std::memory_order_acq_rel);
    if (exclusiveAudioOperation.load(std::memory_order_acquire) != 2)
        return true;
    pluginControlOperationsInFlight.fetch_sub(
        1,
        std::memory_order_acq_rel);
    return false;
}

void StudioAudioEngine::prepareRackRequests(
    const Project& project, std::vector<PluginRuntimeRequest>& requests)
{
    std::erase_if(requests, [&project](const auto& request)
    {
        return project.findTrack(request.trackId) != nullptr && !project.isTrackActive(request.trackId);
    });
    std::vector<PluginRuntimeRequest> ordered;
    std::vector<bool> consumed(requests.size(), false);
    for (const auto& track : project.tracks)
    {
        if (!project.isTrackActive(track.id))
            continue;
        const auto hasRack = std::any_of(track.inserts.cbegin(), track.inserts.cend(),
                                        [](const auto& insert) { return insert.isContainer(); });
        for (const auto& insert : track.inserts)
        {
            const auto found = std::find_if(requests.begin(), requests.end(),
                [&track, &insert](const auto& request)
                { return request.trackId == track.id && request.insertId == insert.id; });
            if (found == requests.end() && !hasRack)
                continue;
            PluginRuntimeRequest request;
            if (found != requests.end())
            {
                const auto index = static_cast<std::size_t>(std::distance(requests.begin(), found));
                consumed[index] = true;
                request = std::move(*found);
            }
            else
            {
                request.trackId = track.id;
                request.insertId = insert.id;
                request.name = insert.name;
                request.deviceIdentifier = insert.bundledDevice ? insert.pluginIdentifier : juce::String();
                request.bridgeMode = insert.bridgeMode;
                request.latencySamples = insert.latencySamples;
                request.tailSeconds = insert.tailSeconds;
                request.missing = !insert.isContainer() && !insert.bundledDevice;
            }
            request.kind = insert.kind;
            request.containerId = insert.containerId;
            request.gainDecibels = insert.gainDecibels;
            request.lastOutputBus = 0;
            for (const auto& route : project.routingConnections)
                if (route.enabled && route.sourceTrackId == track.id && route.sourceInsertId == insert.id)
                    request.lastOutputBus = std::max(request.lastOutputBus, route.sourceBusIndex);
            request.bypassed = request.bypassed || PluginRack::isBypassed(track.inserts, insert);
            ordered.push_back(std::move(request));
        }
    }
    for (std::size_t index = 0; index < requests.size(); ++index)
        if (!consumed[index])
            ordered.push_back(std::move(requests[index]));
    requests = std::move(ordered);
}

void StudioAudioEngine::buildRackRuntime(
    PluginRuntimeGraph& graph, const std::vector<PluginRuntimeRequest>& requests,
    int processingQuantum)
{
    for (const auto& request : requests)
    {
        if (std::none_of(graph.tracks.cbegin(), graph.tracks.cend(),
                        [&request](const auto& track) { return track.trackId == request.trackId; }))
        {
            TrackRuntime track;
            track.key = runtimeKey(request.trackId);
            track.trackId = request.trackId;
            graph.tracks.push_back(std::move(track));
        }
    }
    for (auto& track : graph.tracks)
    {
        const auto inserts = runtimeRackInserts(requests, track.trackId, processingQuantum);
        const auto chain = [&](const auto& self, const juce::String& parentId)
            -> std::vector<RackRuntimeNode>
        {
            std::vector<RackRuntimeNode> nodes;
            for (const auto& insert : inserts)
            {
                if (insert.containerId != parentId)
                    continue;
                RackRuntimeNode node;
                node.insertId = insert.id;
                node.kind = insert.kind;
                node.bypassed = insert.bypassed;
                node.gain = juce::Decibels::decibelsToGain(insert.gainDecibels);
                const auto processor = std::find_if(track.inserts.cbegin(), track.inserts.cend(),
                    [&insert](const auto& runtime) { return runtime.insertId == insert.id; });
                if (processor != track.inserts.cend())
                {
                    node.insertIndex = static_cast<int>(std::distance(track.inserts.cbegin(), processor));
                    auto gainDecibels = insert.gainDecibels;
                    auto* parent = PluginRack::find(inserts, insert.containerId);
                    for (int depth = 0; parent != nullptr && depth < PluginRack::maximumDepth; ++depth)
                    {
                        gainDecibels += parent->gainDecibels;
                        parent = PluginRack::find(inserts, parent->containerId);
                    }
                    track.inserts[static_cast<std::size_t>(node.insertIndex)].routedOutputGain =
                        juce::Decibels::decibelsToGain(gainDecibels);
                }
                if (insert.isContainer())
                    node.children = self(self, insert.id);
                if (insert.kind == PluginInsertKind::parallelSplitter)
                {
                    node.mixBuffer.setSize(2, PluginBridgeSharedState::maxBlockSize);
                    node.mixMidi.ensureSize(PluginBridgeSharedState::maxMidiBytes);
                    for (std::size_t index = 0; index < node.children.size(); ++index)
                    {
                        auto& branch = node.children[index];
                        branch.branchBuffer.setSize(2, PluginBridgeSharedState::maxBlockSize);
                        branch.branchMidi.ensureSize(PluginBridgeSharedState::maxMidiBytes);
                    }
                }
                nodes.push_back(std::move(node));
            }
            return nodes;
        };
        track.roots = chain(chain, {});
    }
}

void StudioAudioEngine::requestPluginRuntime(
    std::vector<PluginRuntimeRequest> requests,
    RenderSnapshot snapshot,
    bool renderOwned)
{
    if (shuttingDown.load(std::memory_order_acquire))
        return;
    if (renderInProgress.load(std::memory_order_acquire)
        && !renderOwned)
        return;
    const auto fingerprint = pluginRuntimeFingerprint(requests);
    auto startBuilder = false;
    auto closeEditors = false;
    {
        const juce::ScopedLock lock(pluginRequestLock);
        const auto snapshotOnlyUpdate =
            !pluginBuilderRunning
            && !hasPendingPluginRequest
            && ((fingerprint == activePluginFingerprint
                 && fingerprint == desiredPluginFingerprint)
                || (requests.empty()
                    && activePluginRequests.empty()));
        if (snapshotOnlyUpdate)
        {
            const auto runtime =
                activePluginRuntime.load(std::memory_order_acquire);
            if (activeSnapshotTemplate != nullptr)
            {
                snapshot.rackDelays = activeSnapshotTemplate->rackDelays;
                for (auto& midiTrack : snapshot.midiTracks)
                {
                    const auto activeTrack = std::find_if(
                        activeSnapshotTemplate->midiTracks.cbegin(),
                        activeSnapshotTemplate->midiTracks.cend(),
                        [&midiTrack](const auto& candidate)
                        {
                            return candidate.runtimeKey
                                == midiTrack.runtimeKey;
                        });
                    if (activeTrack
                        != activeSnapshotTemplate->midiTracks.cend())
                    {
                        midiTrack.activeScheduledState =
                            activeTrack->activeScheduledState;
                    }
                }
            }
            std::vector<PluginRuntimeStatus> statuses;
            {
                const juce::ScopedLock statusLock(pluginStatusLock);
                statuses = pluginStatuses;
            }
            resolvePluginAutomationParameterIds(
                snapshot,
                statuses);
            const auto destination = chooseWritableSnapshot();
            configureRuntimeTiming(
                snapshot,
                activePluginRequests,
                destination);
            activeSnapshotTemplate =
                std::make_shared<RenderSnapshot>(snapshot);
            ++activeSnapshotRevision;
            ++pluginSnapshotRefreshRevision;
            pluginSnapshotRefreshPending = false;
            snapshots[static_cast<std::size_t>(destination)] = std::move(snapshot);
            snapshotGenerations[static_cast<std::size_t>(destination)].store(
                activePluginGeneration,
                std::memory_order_release);
            activeSnapshot.store(destination, std::memory_order_release);
            activeRenderPair.store(renderPair(activePluginGeneration,
                                              destination,
                                              runtime),
                                   std::memory_order_release);
            requestMidiNoteTermination();
            activePluginFingerprint = fingerprint;
            desiredPluginFingerprint = fingerprint;
            for (auto& request : requests)
            {
                const auto origin = activePluginStateOrigins.find(request.insertId);
                if (origin == activePluginStateOrigins.cend()
                    || origin->second != pluginStateHash(request.state))
                    continue;
                const auto previous = std::find_if(activePluginRequests.cbegin(), activePluginRequests.cend(),
                    [&request](const auto& candidate) { return candidate.insertId == request.insertId; });
                if (previous != activePluginRequests.cend())
                    request.state = previous->state;
            }
            activePluginRequests = std::move(requests);
            return;
        }

        if (fingerprint != desiredPluginFingerprint
            || (!pluginBuilderRunning
                && !hasPendingPluginRequest
                && fingerprint != activePluginFingerprint))
        {
            if (exclusiveAudioOperation.load(
                    std::memory_order_acquire)
                == 2)
            {
                pendingEditorCloseRequired = true;
            }
            else
            {
                closeEditors = true;
                pendingEditorCloseRequired = false;
            }
            desiredPluginFingerprint = fingerprint;
            ++desiredPluginGeneration;
            pendingPluginRequests = std::move(requests);
            pendingPluginFingerprint = fingerprint;
            pendingPluginGeneration = desiredPluginGeneration;
            hasPendingPluginRequest = true;
        }

        pendingPluginSnapshot = std::move(snapshot);
        pendingSnapshotGeneration = desiredPluginGeneration;
        if (!pluginBuilderRunning)
        {
            pluginBuilderRunning = true;
            startBuilder = true;
        }
    }

    if (closeEditors)
        closeInProcessEditorsAsync();
    if (startBuilder)
        pluginRuntimeBuilder.addJob([this] { runPluginRuntimeBuilder(); });
}

void StudioAudioEngine::runPluginRuntimeBuilder()
{
    for (;;)
    {
        std::vector<PluginRuntimeRequest> requests;
        juce::String fingerprint;
        std::uint64_t generation = 0;
        auto closeEditorsBeforeBuild = false;
        {
            const juce::ScopedLock lock(pluginRequestLock);
            if (!hasPendingPluginRequest)
            {
                pluginBuilderRunning = false;
                return;
            }

            requests = std::move(pendingPluginRequests);
            fingerprint = pendingPluginFingerprint;
            generation = pendingPluginGeneration;
            pendingPluginFingerprint.clear();
            hasPendingPluginRequest = false;
            buildingPluginFingerprint = fingerprint;
            closeEditorsBeforeBuild = pendingEditorCloseRequired;
            pendingEditorCloseRequired = false;
        }

        if (closeEditorsBeforeBuild
            && !closeInProcessEditorsBeforeRuntimeChange()
            && shuttingDown.load(std::memory_order_acquire))
        {
            return;
        }

        std::map<juce::String, std::uint64_t> stateOrigins;
        for (const auto& request : requests)
            stateOrigins[request.insertId] = pluginStateHash(request.state);
        const auto preserved = preserveLiveAraStates(requests);
        if (preserved.status
            != AraPreservationResult::Status::success)
        {
            logError(
                "plugin.state.preserve",
                preserved.error);
            const juce::ScopedLock lock(pluginRequestLock);
            if (generation == desiredPluginGeneration)
            {
                if (preserved.status
                    == AraPreservationResult::Status::recordingBlocked)
                {
                    pendingPluginRequests = std::move(requests);
                    pendingPluginFingerprint = fingerprint;
                    pendingPluginGeneration = generation;
                    hasPendingPluginRequest = true;
                    buildingPluginFingerprint.clear();
                    if (exclusiveAudioOperation.load(
                            std::memory_order_acquire)
                        == 1)
                    {
                        pluginBuilderRunning = false;
                        return;
                    }
                    continue;
                }
                desiredPluginFingerprint =
                    activePluginFingerprint;
                desiredPluginGeneration = activePluginGeneration;
                pendingPluginSnapshot.reset();
                pendingSnapshotGeneration = 0;
                buildingPluginFingerprint.clear();
            }
            continue;
        }

        std::vector<PluginRuntimeStatus> statuses;
        statuses.reserve(requests.size());
        PluginRuntimeGraph graph;
        auto inProcessFormats =
            std::make_shared<juce::AudioPluginFormatManager>();
        PluginFormats::addSupportedFormats(*inProcessFormats);

        for (auto& request : requests)
        {
            if (shuttingDown.load(std::memory_order_acquire))
                return;
            if (request.kind != PluginInsertKind::plugin)
                continue;

            PluginRuntimeStatus status;
            status.trackId = request.trackId;
            status.insertId = request.insertId;
            status.name = request.name;

            if (request.bypassed)
            {
                status.state = PluginRuntimeStatus::State::bypassed;
                status.message = "Bypassed";
                statuses.push_back(std::move(status));
                continue;
            }

            if (request.missing
                || (!request.description.has_value()
                    && request.deviceIdentifier.isEmpty()))
            {
                status.state = PluginRuntimeStatus::State::missing;
                status.message = "Plugin unavailable";
                statuses.push_back(std::move(status));
                continue;
            }
            if (request.recoveryDisabled)
            {
                status.state = PluginRuntimeStatus::State::failed;
                status.message = "Disabled after an unclean in-process session";
                statuses.push_back(std::move(status));
                continue;
            }

            status.state = PluginRuntimeStatus::State::loading;
            status.message = request.bridgeMode == PluginBridgeMode::sandboxed
                ? "Starting sandbox worker"
                : "Starting reduced-isolation plugin";
            {
                const juce::ScopedLock lock(pluginStatusLock);
                pluginStatuses = statuses;
                pluginStatuses.push_back(status);
            }

            if (request.bridgeMode != PluginBridgeMode::sandboxed)
            {
                if (request.bridgeMode == PluginBridgeMode::araCompatibility
                    && (!request.description.has_value()
                        || !request.description->hasARAExtension))
                {
                    status.state = PluginRuntimeStatus::State::failed;
                    status.message = "Plugin does not advertise ARA 2";
                    statuses.push_back(std::move(status));
                    continue;
                }

                juce::String creationError;
                std::shared_ptr<juce::AudioProcessor> processor;
                juce::AudioPluginInstance* externalInstance = nullptr;
                juce::MemoryBlock processorState = request.state;
                juce::MemoryBlock araState;
                if (request.bridgeMode
                    == PluginBridgeMode::araCompatibility)
                {
                    AraDocumentHost::unpackState(
                        request.state,
                        processorState,
                        araState);
                }
                if (request.deviceIdentifier.isNotEmpty())
                {
                    processor = messageThreadOwnedProcessor(
                        DeviceRegistry::create(
                            request.deviceIdentifier));
                    if (processor == nullptr)
                    {
                        creationError =
                            "Bundled device is unavailable: "
                            + request.deviceIdentifier;
                    }
                }
                else
                {
                    std::unique_ptr<juce::AudioPluginInstance> instance;
                    if (request.description->pluginFormatName == "CLAP")
                    {
                        instance = ClapPluginInstance::create(
                            *request.description,
                            currentSampleRate(),
                            PluginBridgeSharedState::maxBlockSize,
                            creationError);
                    }
                    else
                    {
                        struct InstanceCreationState
                        {
                            std::mutex mutex;
                            std::condition_variable condition;
                            std::unique_ptr<juce::AudioPluginInstance>
                                instance;
                            juce::String error;
                            bool completed = false;
                        };
                        const auto creation =
                            std::make_shared<InstanceCreationState>();
                        const auto started = juce::MessageManager::callSync(
                            [formats = inProcessFormats,
                             creation,
                             description = *request.description,
                             runtimeSampleRate = currentSampleRate()]
                            {
                                formats->createPluginInstanceAsync(
                                    description,
                                    runtimeSampleRate,
                                    PluginBridgeSharedState::maxBlockSize,
                                    [creation](
                                        std::unique_ptr<
                                            juce::AudioPluginInstance>
                                            createdInstance,
                                        const juce::String& error)
                                    {
                                        {
                                            const std::lock_guard lock(
                                                creation->mutex);
                                            creation->instance =
                                                std::move(
                                                    createdInstance);
                                            creation->error = error;
                                            creation->completed = true;
                                        }
                                        creation->condition.notify_one();
                                    });
                                return true;
                            });
                        if (!started.has_value())
                        {
                            creationError =
                                "The message thread is unavailable.";
                        }
                        else
                        {
                            std::unique_lock lock(creation->mutex);
                            const auto completed =
                                creation->condition.wait_for(
                                    lock,
                                    std::chrono::seconds(5),
                                    [this, creation]
                                    {
                                        return creation->completed
                                            || shuttingDown.load(
                                                std::memory_order_acquire);
                                    });
                            if (creation->completed)
                            {
                                instance =
                                    std::move(creation->instance);
                                creationError = creation->error;
                            }
                            else if (!completed)
                            {
                                creationError =
                                    "Timed out while creating the in-process plugin.";
                            }
                        }
                    }
                    if (shuttingDown.load(std::memory_order_acquire))
                        return;
                    externalInstance = instance.get();
                    processor = messageThreadOwnedProcessor(
                        std::move(instance));
                }
                if (processor == nullptr)
                {
                    status.state = PluginRuntimeStatus::State::failed;
                    status.message = creationError.isNotEmpty()
                        ? creationError
                        : "In-process plugin instantiation failed";
                    statuses.push_back(std::move(status));
                    continue;
                }
                if (!processorState.isEmpty())
                {
                    if (auto* validated =
                            dynamic_cast<ValidatedPluginStateTarget*>(
                                processor.get()))
                    {
                        if (const auto stateResult =
                                validated->restoreValidatedState(
                                    processorState.getData(),
                                    static_cast<int>(
                                        processorState.getSize()));
                            stateResult.failed())
                        {
                            status.state =
                                PluginRuntimeStatus::State::failed;
                            status.message =
                                stateResult.getErrorMessage();
                            statuses.push_back(std::move(status));
                            continue;
                        }
                    }
                    else
                    {
                        processor->setStateInformation(
                            processorState.getData(),
                            static_cast<int>(
                                processorState.getSize()));
                    }
                }
                if (const auto configured = configurePluginAudioBuses(*processor, request.sidechainChannels, request.lastOutputBus);
                    configured.failed())
                {
                    status.state = PluginRuntimeStatus::State::failed;
                    status.message = configured.getErrorMessage();
                    statuses.push_back(std::move(status));
                    continue;
                }
                std::unique_ptr<AraDocumentHost> araDocument;
                if (request.bridgeMode == PluginBridgeMode::araCompatibility)
                {
                    araDocument = std::make_unique<AraDocumentHost>();
                    if (externalInstance == nullptr)
                    {
                        processor->releaseResources();
                        status.state = PluginRuntimeStatus::State::failed;
                        status.message =
                            "ARA mode requires an external plugin instance.";
                        statuses.push_back(std::move(status));
                        continue;
                    }
                    if (const auto result = araDocument->bind(
                            *externalInstance,
                            request.araDocument,
                            araState);
                        result.failed())
                    {
                        status.state = PluginRuntimeStatus::State::failed;
                        status.message = result.getErrorMessage();
                        statuses.push_back(std::move(status));
                        continue;
                    }
                }
                processor->setNonRealtime(request.nonRealtime);
                processor->prepareToPlay(
                    currentSampleRate(),
                    PluginBridgeSharedState::maxBlockSize);
                if (const auto* clap = dynamic_cast<const ClapPluginInstance*>(processor.get()))
                    if (const auto prepared = clap->preparationResult(); prepared.failed())
                    {
                        status.state = PluginRuntimeStatus::State::failed;
                        status.message = prepared.getErrorMessage();
                        statuses.push_back(std::move(status));
                        continue;
                    }

                auto track = std::find_if(
                    graph.tracks.begin(),
                    graph.tracks.end(),
                    [&request](const auto& candidate)
                    {
                        return candidate.key == runtimeKey(request.trackId);
                    });
                if (track == graph.tracks.end())
                {
                    graph.tracks.push_back({
                        runtimeKey(request.trackId),
                        request.trackId,
                        {},
                        {}
                    });
                    track = std::prev(graph.tracks.end());
                }
                track->trackId = request.trackId;

                InsertRuntime insertRuntime;
                insertRuntime.insertId = request.insertId;
                insertRuntime.name = request.name;
                insertRuntime.failureDelay.delaySamples =
                    std::max(0, processor->getLatencySamples());
                insertRuntime.failureDelay.state =
                    std::make_shared<
                        RenderSource::DelayCompensator::State>();
                insertRuntime.failureDelay.state->buffer.setSize(
                    2,
                    insertRuntime.failureDelay.delaySamples
                        + PluginBridgeSharedState::maxBlockSize
                        + 1);
                insertRuntime.failureDelay.state->buffer.clear();
                insertRuntime.inProcessBuffer.setSize(
                    std::max({
                        2,
                        processor->getTotalNumInputChannels(),
                        processor->getTotalNumOutputChannels()
                    }),
                    PluginBridgeSharedState::maxBlockSize,
                    false,
                    true,
                    false);
                insertRuntime.inProcessBuffer.clear();
                status.latencySamples = processor->getLatencySamples();
                status.tailSeconds = processor->getTailLengthSeconds();
                status.outputBusNames = pluginOutputBusNames(pluginOutputBuses(*processor));
                {
                    const auto& parameters = processor->getParameters();
                    for (int index = 0; index < parameters.size(); ++index)
                    {
                        const auto* parameter = parameters[index];
                        const auto* hosted = dynamic_cast<
                            const juce::HostedAudioProcessorParameter*>(
                            parameter);
                        const auto* ranged = dynamic_cast<
                            const juce::RangedAudioParameter*>(
                            parameter);
                        status.parameters.push_back({
                            index,
                            hosted != nullptr
                                ? hosted->getParameterID()
                                : ranged != nullptr
                                ? ranged->paramID
                                : juce::String(index),
                            parameter->getName(128),
                            parameter->getValue(),
                            parameter->isAutomatable(),
                            parameter->isDiscrete() ? std::max(2, parameter->getNumSteps()) : 0
                        });
                    }
                }
                request.latencySamples = status.latencySamples;
                request.tailSeconds = status.tailSeconds;
                insertRuntime.inProcess = std::move(processor);
                insertRuntime.araDocument = std::move(araDocument);
                track->inserts.push_back(std::move(insertRuntime));
                status.state = PluginRuntimeStatus::State::ready;
                status.message =
                    request.deviceIdentifier.isNotEmpty()
                    ? "Bundled device ready"
                    : request.bridgeMode == PluginBridgeMode::araCompatibility
                    ? "ARA compatibility ready - reduced isolation"
                    : "Trusted in-process ready";
                statuses.push_back(std::move(status));
                continue;
            }

            auto bridge = std::make_unique<PluginBridgeClient>(
                pluginBridgeWorkerExecutable);
            const auto result = bridge->startPlugin(*request.description,
                                                    currentSampleRate(),
                                                    juce::jlimit(
                                                        1,
                                                        PluginBridgeSharedState::maxBlockSize,
                                                        deviceBlockSize.load(
                                                            std::memory_order_acquire)),
                                                    request.state,
                                                    request.sidechainChannels,
                                                    request.nonRealtime, request.lastOutputBus);
            if (result.failed())
            {
                auto track = std::find_if(graph.tracks.begin(),
                                          graph.tracks.end(),
                                          [&request](const auto& candidate)
                {
                    return candidate.key == runtimeKey(request.trackId);
                });
                if (track == graph.tracks.end())
                {
                    graph.tracks.push_back({
                        runtimeKey(request.trackId),
                        request.trackId,
                        {},
                        {}
                    });
                    track = std::prev(graph.tracks.end());
                }
                track->trackId = request.trackId;

                InsertRuntime failedRuntime;
                failedRuntime.insertId = request.insertId;
                failedRuntime.name = request.name;
                failedRuntime.failureDelay.delaySamples
                    = deviceBlockSize.load(std::memory_order_acquire)
                    + std::max(0, request.latencySamples);
                failedRuntime.failureDelay.state =
                    std::make_shared<
                        RenderSource::DelayCompensator::State>();
                failedRuntime.failureDelay.state->buffer.setSize(
                    2,
                    failedRuntime.failureDelay.delaySamples
                        + PluginBridgeSharedState::maxBlockSize
                        + 1);
                failedRuntime.failureDelay.state->buffer.clear();
                track->inserts.push_back(std::move(failedRuntime));

                status.state = PluginRuntimeStatus::State::failed;
                status.message = result.getErrorMessage();
                statuses.push_back(std::move(status));
                continue;
            }

            auto track = std::find_if(graph.tracks.begin(),
                                      graph.tracks.end(),
                                      [&request](const auto& candidate)
            {
                return candidate.key == runtimeKey(request.trackId);
            });
            if (track == graph.tracks.end())
            {
                graph.tracks.push_back({
                    runtimeKey(request.trackId),
                    request.trackId,
                    {},
                    {}
                });
                track = std::prev(graph.tracks.end());
            }
            track->trackId = request.trackId;

            InsertRuntime insertRuntime;
            insertRuntime.insertId = request.insertId;
            insertRuntime.name = request.name;
            insertRuntime.failureDelay.delaySamples
                = deviceBlockSize.load(std::memory_order_acquire)
                + bridge->reportedLatencySamples();
            insertRuntime.failureDelay.state =
                std::make_shared<
                    RenderSource::DelayCompensator::State>();
            insertRuntime.failureDelay.state->buffer.setSize(
                2,
                insertRuntime.failureDelay.delaySamples
                    + PluginBridgeSharedState::maxBlockSize
                    + 1);
            insertRuntime.failureDelay.state->buffer.clear();
            insertRuntime.bridge = std::move(bridge);
            if (request.lastOutputBus > 0)
            {
                insertRuntime.bridgeOutputBuffer.setSize(PluginBridgeSharedState::maxChannels,
                    PluginBridgeSharedState::maxBlockSize);
                insertRuntime.bridgeOutputBuffer.clear();
            }
            track->inserts.push_back(std::move(insertRuntime));
            status.state = PluginRuntimeStatus::State::ready;
            status.message = "Sandbox ready";
            status.latencySamples = track->inserts.back().bridge->reportedLatencySamples();
            status.tailSeconds = track->inserts.back().bridge->reportedTailSeconds();
            status.parameters =
                track->inserts.back().bridge->parameterDescriptors();
            status.outputBusNames = pluginOutputBusNames(track->inserts.back().bridge->outputBuses());
            request.latencySamples = status.latencySamples;
            request.tailSeconds = status.tailSeconds;
            statuses.push_back(std::move(status));
        }

        buildRackRuntime(
            graph, requests,
            juce::jlimit(1, PluginBridgeSharedState::maxBlockSize,
                         deviceBlockSize.load(std::memory_order_acquire)));
        {
            const juce::ScopedLock lock(pluginRequestLock);
            if (generation != desiredPluginGeneration)
            {
                buildingPluginFingerprint.clear();
                continue;
            }
            if (!pendingPluginSnapshot.has_value()
                || pendingSnapshotGeneration != generation)
            {
                buildingPluginFingerprint.clear();
                continue;
            }

            resolvePluginAutomationParameterIds(
                *pendingPluginSnapshot,
                statuses);
            const auto runtimeDestination = chooseWritableRuntime();
            const auto snapshotDestination = chooseWritableSnapshot();
            pendingPluginSnapshot->rackDelays.clear();
            configureRuntimeTiming(
                *pendingPluginSnapshot,
                requests,
                snapshotDestination);
            activeSnapshotTemplate =
                std::make_shared<RenderSnapshot>(
                    *pendingPluginSnapshot);
            ++activeSnapshotRevision;
            ++pluginSnapshotRefreshRevision;
            pluginSnapshotRefreshPending = false;
            // Retired processors may dispatch to the message thread during destruction.
            std::swap(pluginRuntimeGraphs[static_cast<std::size_t>(runtimeDestination)], graph);
            snapshots[static_cast<std::size_t>(snapshotDestination)]
                = std::move(*pendingPluginSnapshot);
            pendingPluginSnapshot.reset();
            pluginRuntimeGenerations[static_cast<std::size_t>(runtimeDestination)].store(
                generation,
                std::memory_order_release);
            snapshotGenerations[static_cast<std::size_t>(snapshotDestination)].store(
                generation,
                std::memory_order_release);
            activePluginRuntime.store(runtimeDestination, std::memory_order_release);
            activeSnapshot.store(snapshotDestination, std::memory_order_release);
            activeRenderPair.store(renderPair(generation,
                                              snapshotDestination,
                                              runtimeDestination),
                                   std::memory_order_release);
            {
                const juce::ScopedLock statusLock(pluginStatusLock);
                pluginStatuses = std::move(statuses);
            }
            activePluginFingerprint = fingerprint;
            activePluginGeneration = generation;
            activePluginRequests = requests;
            activePluginStateOrigins = std::move(stateOrigins);
            buildingPluginFingerprint.clear();
        }
        pluginLateBlocks.store(0, std::memory_order_relaxed);
    }
}

juce::String StudioAudioEngine::pluginRuntimeFingerprint(
    const std::vector<PluginRuntimeRequest>& requests) const
{
    juce::String fingerprint = juce::String(currentSampleRate(), 3)
        + "|"
        + juce::String(deviceBlockSize.load(std::memory_order_acquire))
        + "|";
    for (const auto& request : requests)
    {
        const auto stateHash = pluginStateHash(request.state);

        fingerprint << request.trackId
                    << ":"
                    << request.insertId
                    << ":"
                    << static_cast<int>(request.kind)
                    << ":"
                    << request.containerId
                    << ":"
                    << juce::String(request.gainDecibels, 6)
                    << ":"
                    << (request.bypassed ? "b" : "e")
                    << ":"
                    << (request.missing ? "m" : "a")
                    << ":"
                    << pluginBridgeModeToString(request.bridgeMode)
                    << (request.nonRealtime ? ":offline" : ":realtime")
                    << ":"
                    << (request.recoveryDisabled ? "r" : "n")
                    << ":"
                    << juce::String(request.catalogRevision)
                    << ":"
                    << juce::String::toHexString(static_cast<juce::int64>(stateHash))
                    << ":";
        fingerprint << request.deviceIdentifier
                    << ":"
                    << request.sidechainChannels
                    << ":"
                    << request.lastOutputBus
                    << ":";
        if (request.araDocument != nullptr)
            fingerprint << request.araDocument->revision;
        fingerprint << ":";
        if (request.description.has_value())
            fingerprint << request.description->createIdentifierString();
        fingerprint << ";";
    }
    return fingerprint;
}

std::uint64_t StudioAudioEngine::runtimeKey(const juce::String& trackId) noexcept
{
    return midiInputTrackKey(trackId);
}

void StudioAudioEngine::requestMidiNoteTermination() noexcept
{
    midiTerminationRequested.fetch_add(
        1,
        std::memory_order_acq_rel);
}

std::uint64_t StudioAudioEngine::renderPair(std::uint64_t generation,
                                            int snapshotIndex,
                                            int runtimeIndex) noexcept
{
    return (generation << 4)
        | (static_cast<std::uint64_t>(snapshotIndex & 0x3) << 2)
        | static_cast<std::uint64_t>(runtimeIndex & 0x3);
}

int StudioAudioEngine::chooseWritableRuntime() const noexcept
{
    for (;;)
    {
        const auto pair =
            activeRenderPair.load(std::memory_order_acquire);
        const auto active = static_cast<int>(pair & 0x3);
        for (int index = 0;
             index
                 < static_cast<int>(pluginRuntimeGraphs.size());
             ++index)
        {
            if (index != active
                && pluginRuntimeReaders[
                       static_cast<std::size_t>(index)].load(
                       std::memory_order_seq_cst)
                    == 0)
                return index;
        }
        juce::Thread::sleep(1);
    }
}

void StudioAudioEngine::audioDeviceIOCallbackWithContext(const float* const* inputChannelData,
                                                         int numInputChannels,
                                                         float* const* outputChannelData,
                                                         int numOutputChannels,
                                                         int numSamples,
                                                         const juce::AudioIODeviceCallbackContext&)
{
    audioCallbacksInFlight.fetch_add(1, std::memory_order_acq_rel);
    AtomicCounterScope callbackScope { audioCallbacksInFlight };
    const auto captureRealtimeMidi =
        !renderInProgress.load(std::memory_order_acquire);
    const auto streamBlockStart = captureRealtimeMidi
        ? streamSampleClock.fetch_add(
              numSamples,
              std::memory_order_acq_rel)
        : streamSampleClock.load(std::memory_order_acquire);

    for (int channel = 0; channel < numOutputChannels; ++channel)
        if (outputChannelData[channel] != nullptr)
            juce::FloatVectorOperations::clear(outputChannelData[channel], numSamples);

    std::array<const float*, maximumHardwareAudioChannels>
        physicalInputData {};
    if (physicalInputChannelCount > 0)
    {
        for (auto channel = 0;
             channel < physicalInputChannelCount;
             ++channel)
        {
            const auto callbackChannel =
                physicalInputToCallbackChannel[
                    static_cast<std::size_t>(channel)];
            if (inputChannelData != nullptr
                && callbackChannel >= 0
                && callbackChannel < numInputChannels)
            {
                physicalInputData[static_cast<std::size_t>(channel)]
                    = inputChannelData[callbackChannel];
            }
        }
        inputChannelData = physicalInputData.data();
        numInputChannels = physicalInputChannelCount;
    }

    std::array<float*, maximumHardwareAudioChannels>
        physicalOutputData {};
    if (physicalOutputChannelCount > 0)
    {
        for (auto channel = 0;
             channel < physicalOutputChannelCount;
             ++channel)
        {
            const auto callbackChannel =
                physicalOutputToCallbackChannel[
                    static_cast<std::size_t>(channel)];
            if (callbackChannel >= 0
                && callbackChannel < numOutputChannels)
            {
                physicalOutputData[static_cast<std::size_t>(channel)]
                    = outputChannelData[callbackChannel];
            }
        }
        outputChannelData = physicalOutputData.data();
        numOutputChannels = physicalOutputChannelCount;
    }

    if (pluginResetInProgress.load(std::memory_order_acquire))
        return;

    const auto calibrationBlockActive = calibrationActive.load(
        std::memory_order_acquire);
    const auto calibrationElapsed = calibrationBlockActive
        ? calibrationSamplesElapsed.load(std::memory_order_relaxed)
        : 0;
    if (calibrationBlockActive && calibrationElapsed > 0)
    {
        const auto inputChannel = calibrationInputChannel.load(
            std::memory_order_relaxed);
        const auto* input = inputChannel < numInputChannels
            ? inputChannelData[inputChannel]
            : nullptr;
        if (input != nullptr)
        {
            for (int sample = 0; sample < numSamples; ++sample)
            {
                if (std::abs(input[sample]) < 0.2f)
                    continue;
                calibrationLatencySamples.store(
                    static_cast<int>(calibrationElapsed + sample),
                    std::memory_order_release);
                calibrationActive.store(false, std::memory_order_release);
                calibrationResultReady.store(true, std::memory_order_release);
                break;
            }
        }
    }

    auto recordingBlockActive = false;
    RecordingCallbackScope recordingScope;
    if (recordingAccepting.load(std::memory_order_acquire))
    {
        recordingCallbacksInFlight.fetch_add(1, std::memory_order_acq_rel);
        recordingScope.counter = &recordingCallbacksInFlight;
        if (recordingAccepting.load(std::memory_order_acquire))
        {
            recordingBlockActive = true;
            const auto recorderCount = activeRecorderCount.load(std::memory_order_acquire);
            const auto callbackStart = playheadSample.load(std::memory_order_acquire);
            const auto captureStart = recordingCaptureStartSample.load(
                std::memory_order_relaxed);
            const auto captureEnd = recordingCaptureEndSample.load(
                std::memory_order_relaxed);
            const auto captureRange = recordingCaptureRange(
                callbackStart,
                numSamples,
                captureStart,
                captureEnd);

            if (captureRange.samples > 0)
            {
                std::array<int, maximumRecordingTracks> freeSamples {};
                for (int index = 0; index < recorderCount; ++index)
                {
                    freeSamples[static_cast<std::size_t>(index)]
                        = recorders[static_cast<std::size_t>(index)]->availableSamples();
                }

                const auto captureSamples = synchronizedCaptureSamples(
                    captureRange.samples,
                    std::span<const int>(freeSamples.data(),
                                         static_cast<std::size_t>(recorderCount)));
                const auto droppedSamples = captureRange.samples - captureSamples;
                for (int index = 0; index < recorderCount; ++index)
                {
                    auto& recorder = recorders[static_cast<std::size_t>(index)];
                    recorder->noteDroppedSamples(droppedSamples);
                    recorder->push(inputChannelData,
                                   numInputChannels,
                                   captureRange.sourceOffset,
                                   captureSamples);
                }
            }
        }
    }

    auto midiRecordingBlockActive = false;
    RecordingCallbackScope midiRecordingScope;
    const auto midiRecordingCandidateGeneration =
        midiRecordingGeneration.load(std::memory_order_acquire);
    if (captureRealtimeMidi
        && midiRecordingActive.load(std::memory_order_acquire))
    {
        midiRecordingCallbacksInFlight.fetch_add(
            1,
            std::memory_order_acq_rel);
        midiRecordingScope.counter =
            &midiRecordingCallbacksInFlight;
        // This second observation is the block admission boundary used by stop.
        midiRecordingBlockActive =
            midiRecordingActive.load(std::memory_order_acquire)
            && midiRecordingCandidateGeneration
                == midiRecordingGeneration.load(
                    std::memory_order_acquire);
    }

    incomingMidi.clear();
    midiCollector.removeNextBlockOfMessages(
        incomingMidi,
        numSamples);
#if defined(STUDIO_DUO_TESTING)
    incomingMidi.addEvents(
        testingMidiInput,
        0,
        numSamples,
        0);
    testingMidiInput.clear();
#endif
    auto softwareMidiCount = 0;
    if (captureRealtimeMidi)
    {
        const auto timelineBlockStart = playheadSample.load(std::memory_order_acquire);
        midiCapture.push(
            incomingMidi,
            streamBlockStart,
            timelineBlockStart);
        int firstStart = 0, firstCount = 0, secondStart = 0, secondCount = 0;
        softwareMidiFifo.prepareToRead(
            softwareMidiCapacity, firstStart, firstCount, secondStart, secondCount);
        const auto now = juce::Time::getMillisecondCounterHiRes() * 0.001;
        const auto generation = softwareMidiGeneration.load(std::memory_order_acquire);
        const auto readSoftwareMidi = [&](int start, int count)
        {
            for (auto index = start; index < start + count; ++index)
            {
                const auto& queued = queuedSoftwareMidi[static_cast<std::size_t>(index)];
                if (queued.generation != generation)
                    continue;
                auto& event = incomingSoftwareMidi[static_cast<std::size_t>(softwareMidiCount++)];
                event = queued;
                const auto offset = static_cast<double>(numSamples)
                    + (event.timestampSeconds - now) * currentSampleRate();
                event.samplePosition = static_cast<int>(std::round(
                    juce::jlimit(0.0, static_cast<double>(numSamples - 1), offset)));
                midiCapture.pushEvent(
                    juce::MidiMessage(event.data.data(), event.size, 0.0),
                    streamBlockStart + event.samplePosition,
                    timelineBlockStart + event.samplePosition,
                    event.targetTrackKey);
            }
        };
        readSoftwareMidi(firstStart, firstCount);
        readSoftwareMidi(secondStart, secondCount);
        softwareMidiFifo.finishedRead(firstCount + secondCount);
        if (midiRecordingBlockActive)
        {
            midiRecordingCompletedOrdinal.store(
                midiCapture.writeOrdinal(),
                std::memory_order_release);
            midiRecordingCompletedUnsupported.store(
                midiCapture.unsupportedEventCount(),
                std::memory_order_release);
            const auto captureStart =
                midiRecordingCaptureStartStreamSample.load(
                    std::memory_order_relaxed);
            const auto requestedEnd =
                midiRecordingCaptureEndStreamSample.load(
                    std::memory_order_relaxed);
            auto completedEnd = streamBlockStart + numSamples;
            if (requestedEnd >= 0)
                completedEnd = std::min(completedEnd, requestedEnd);
            midiRecordingCompletedStreamSample.store(
                std::max(captureStart, completedEnd),
                std::memory_order_release);
        }
    }

    if (pluginStateOperationActive.load(std::memory_order_acquire))
    {
        outputLeftPeak.store(0.0f, std::memory_order_relaxed);
        outputRightPeak.store(0.0f, std::memory_order_relaxed);
        return;
    }

    if (numOutputChannels == 0)
    {
        outputLeftPeak.store(0.0f, std::memory_order_relaxed);
        outputRightPeak.store(0.0f, std::memory_order_relaxed);
        return;
    }

    auto leftPeakValue = 0.0f;
    auto rightPeakValue = 0.0f;
    const auto recordingSessionPresent = activeRecorderCount.load(std::memory_order_acquire) > 0;
    const auto transportRunning = recordingBlockActive
        || (!recordingSessionPresent
            && playing.load(std::memory_order_acquire));
    const auto monitoringBlockActive = !calibrationBlockActive
        && monitoringEnabled.load(std::memory_order_acquire)
        && inputChannelData != nullptr
        && numInputChannels > 0;
    const auto midiBlockActive = !incomingMidi.isEmpty() || softwareMidiCount > 0;
    const auto midiAuditionActive =
        midiInputEnabled.load(std::memory_order_acquire)
        || softwareMidiAuditionEnabled.load(std::memory_order_acquire);
    const auto midiTerminationPending =
        midiTerminationRequested.load(std::memory_order_acquire)
        != midiTerminationHandled.load(std::memory_order_acquire);
    if (transportRunning
        || monitoringBlockActive
        || midiBlockActive
        || midiAuditionActive
        || midiTerminationPending)
    {
        int snapshotIndex = 0;
        int runtimeIndex = 0;
        for (;;)
        {
            const auto pair = activeRenderPair.load(std::memory_order_acquire);
            runtimeIndex = static_cast<int>(pair & 0x3);
            snapshotIndex = static_cast<int>((pair >> 2) & 0x3);
            snapshotReaders[
                static_cast<std::size_t>(snapshotIndex)].fetch_add(
                1,
                std::memory_order_seq_cst);
            pluginRuntimeReaders[
                static_cast<std::size_t>(runtimeIndex)].fetch_add(
                1,
                std::memory_order_seq_cst);
            if (pair == activeRenderPair.load(std::memory_order_acquire))
                break;
            pluginRuntimeReaders[
                static_cast<std::size_t>(runtimeIndex)].fetch_sub(
                1,
                std::memory_order_seq_cst);
            snapshotReaders[
                static_cast<std::size_t>(snapshotIndex)].fetch_sub(
                1,
                std::memory_order_seq_cst);
        }
        readingSnapshot.store(snapshotIndex, std::memory_order_release);
        readingPluginRuntime.store(runtimeIndex, std::memory_order_release);
        struct RenderPairScope
        {
            ~RenderPairScope()
            {
                readingRuntime.store(-1, std::memory_order_release);
                readingSnapshot.store(-1, std::memory_order_release);
                runtimeReaders.fetch_sub(
                    1,
                    std::memory_order_seq_cst);
                snapshotReaders.fetch_sub(
                    1,
                    std::memory_order_seq_cst);
            }
            std::atomic<int>& snapshotReaders;
            std::atomic<int>& runtimeReaders;
            std::atomic<int>& readingSnapshot;
            std::atomic<int>& readingRuntime;
        } renderPairScope {
            snapshotReaders[static_cast<std::size_t>(snapshotIndex)],
            pluginRuntimeReaders[
                static_cast<std::size_t>(runtimeIndex)],
            readingSnapshot,
            readingPluginRuntime
        };
        struct BridgeDeviceBlockScope
        {
            BridgeDeviceBlockScope(PluginRuntimeGraph& value, bool shouldBatch)
                : graph(value), enabled(shouldBatch)
            {
                if (enabled)
                    for (auto& track : graph.tracks)
                        for (auto& insert : track.inserts)
                            if (insert.bridge != nullptr)
                                insert.bridge->beginDeviceBlock();
            }
            ~BridgeDeviceBlockScope()
            {
                if (enabled)
                    for (auto& track : graph.tracks)
                        for (auto& insert : track.inserts)
                            if (insert.bridge != nullptr)
                                insert.bridge->endDeviceBlock();
            }
            PluginRuntimeGraph& graph;
            bool enabled;
        } bridgeDeviceBlockScope {
            pluginRuntimeGraphs[static_cast<std::size_t>(runtimeIndex)],
            numSamples <= PluginBridgeSharedState::maxBlockSize
        };

        auto& snapshot = snapshots[static_cast<std::size_t>(snapshotIndex)];
        mergeSnapshotTransitionHandoffs(
            snapshot,
            -1,
            0);
        auto position = playheadSample.load(std::memory_order_acquire);
        const auto renderingRecording = recordingBlockActive;
        const auto renderLooping = transportRunning
            && snapshot.loopEnabled
            && (!renderingRecording
                || recordingLoopEnabled.load(std::memory_order_relaxed));
        const auto recordingTransportEnd = renderingRecording
            ? recordingTransportEndSample.load(std::memory_order_relaxed)
            : -1;
        if (renderLooping)
        {
            position = wrapLoopPosition(
                position,
                snapshot.loopStartSample,
                snapshot.loopEndSample);
        }
        auto outputOffset = 0;

        while (outputOffset < numSamples)
        {
            auto samplesThisBlock = std::min(
                numSamples - outputOffset,
                PluginBridgeSharedState::maxBlockSize);
            if (renderLooping)
            {
                samplesThisBlock = static_cast<int>(
                    std::min<std::int64_t>(
                        samplesThisBlock,
                        snapshot.loopEndSample - position));
            }

            if (recordingTransportEnd >= 0)
            {
                if (position >= recordingTransportEnd)
                {
                    playing.store(false, std::memory_order_release);
                    requestMidiNoteTermination();
                    break;
                }
                samplesThisBlock = static_cast<int>(std::min<std::int64_t>(
                    samplesThisBlock,
                    recordingTransportEnd - position));
            }

            const auto terminationOrdinal =
                midiTerminationRequested.load(
                    std::memory_order_acquire);
            const auto terminateScheduledNotes =
                terminationOrdinal
                != midiTerminationHandled.load(
                    std::memory_order_acquire);
            snapshot.masterBuffer.clear(0, 0, samplesThisBlock);
            snapshot.masterBuffer.clear(1, 0, samplesThisBlock);
            for (auto& track : snapshot.tracks)
            {
                if (!track.processing)
                {
                    if (track.meterIndex >= 0 && track.meterIndex < static_cast<int>(meterSlots.size()))
                    {
                        auto& meter = meterSlots[static_cast<std::size_t>(track.meterIndex)];
                        if (meter.runtimeKey.load(std::memory_order_acquire) == track.runtimeKey)
                        {
                            meter.preFaderLeft.store(0.0f, std::memory_order_relaxed);
                            meter.preFaderRight.store(0.0f, std::memory_order_relaxed);
                            meter.postFaderLeft.store(0.0f, std::memory_order_relaxed);
                            meter.postFaderRight.store(0.0f, std::memory_order_relaxed);
                        }
                    }
                    continue;
                }
                track.processingBuffer.clear(0, 0, samplesThisBlock);
                track.processingBuffer.clear(1, 0, samplesThisBlock);
                for (auto& sidechain : track.sidechains)
                {
                    sidechain.buffer.clear(0, 0, samplesThisBlock);
                    sidechain.buffer.clear(1, 0, samplesThisBlock);
                }
                for (auto& route : track.routes)
                {
                    route.processingBuffer.clear(0, 0, samplesThisBlock);
                    route.processingBuffer.clear(1, 0, samplesThisBlock);
                }
            }
            for (auto& midiTrack : snapshot.midiTracks)
            {
                if (midiTrack.active)
                {
                    midiTrack.processingBuffer.clear(0, 0, samplesThisBlock);
                    midiTrack.processingBuffer.clear(1, 0, samplesThisBlock);
                }
                midiTrack.midi.clear();
                if (terminateScheduledNotes)
                {
                    flushActiveMidiNotes(
                        midiTrack,
                        midiTrack.midi,
                        0);
                }
                if (transportRunning && midiTrack.active)
                {
                    addMidiClipEvents(
                        midiTrack,
                        position,
                        samplesThisBlock,
                        midiTrack.midi);
                }
                if (midiTrack.inputArmed)
                {
                    midiTrack.midi.addEvents(
                        incomingMidi,
                        outputOffset,
                        samplesThisBlock,
                        -outputOffset);
                }
                for (int index = 0; index < softwareMidiCount; ++index)
                {
                    const auto& event = incomingSoftwareMidi[static_cast<std::size_t>(index)];
                    if (event.targetTrackKey != midiTrack.runtimeKey
                        || event.generation != softwareMidiGeneration.load(std::memory_order_acquire)
                        || event.samplePosition < outputOffset
                        || event.samplePosition >= outputOffset + samplesThisBlock)
                        continue;
                    const juce::MidiMessage message(event.data.data(), event.size, 0.0);
                    if (!midiTrack.active && !midiReleaseMessage(message))
                        continue;
                    midiTrack.midi.addEvent(message, event.samplePosition - outputOffset);
                    trackActiveMidiMessage(midiTrack, message);
                }
            }
            if (terminateScheduledNotes)
            {
                midiTerminationHandled.store(
                    terminationOrdinal,
                    std::memory_order_release);
            }

            for (auto& midiTrack : snapshot.midiTracks)
            {
                if (midiTrack.active && midiTrack.audioTrackIndex < 0)
                {
                    float* midiChannels[] {
                        midiTrack.processingBuffer.getWritePointer(0),
                        midiTrack.processingBuffer.getWritePointer(1)
                    };
                    juce::AudioBuffer<float> midiView(
                        midiChannels,
                        2,
                        samplesThisBlock);
                    processRuntimeChain(
                        midiTrack.runtimeKey,
                        midiView,
                        nullptr,
                        nullptr,
                        position,
                        &midiTrack.midi);
                }
                for (const auto& destination :
                     midiTrack.destinations)
                {
                    if (destination.trackIndex < 0
                        || destination.trackIndex
                            >= static_cast<int>(
                                snapshot.midiTracks.size()))
                        continue;
                    auto& destinationTrack = snapshot.midiTracks[
                        static_cast<std::size_t>(
                            destination.trackIndex)];
                    auto& destinationMidi =
                        destinationTrack.midi;
                    if (destination.midiChannel == 0 && destinationTrack.active)
                    {
                        destinationMidi.addEvents(
                            midiTrack.midi,
                            0,
                            samplesThisBlock,
                            0);
                        for (const auto metadata : midiTrack.midi)
                        {
                            trackActiveMidiMessage(
                                destinationTrack,
                                metadata.getMessage());
                        }
                        continue;
                    }
                    for (const auto metadata : midiTrack.midi)
                    {
                        if ((destination.midiChannel == 0 || metadata.getMessage().getChannel() == destination.midiChannel)
                            && (destinationTrack.active || midiReleaseMessage(metadata.getMessage())))
                        {
                            destinationMidi.addEvent(
                                metadata.getMessage(),
                                metadata.samplePosition);
                            trackActiveMidiMessage(
                                destinationTrack,
                                metadata.getMessage());
                        }
                    }
                }
            }

            for (auto& track : snapshot.tracks)
            {
                if (!track.processing)
                    continue;

                auto inputPeakLeft = 0.0f;
                auto inputPeakRight = 0.0f;
                if (track.inputMetering)
                {
                    const auto* monitorLeft =
                        track.inputChannel < numInputChannels
                        ? inputChannelData[track.inputChannel]
                        : nullptr;
                    const auto* monitorRight =
                        track.inputChannels > 1
                            && track.inputChannel + 1
                                < numInputChannels
                        ? inputChannelData[track.inputChannel + 1]
                        : monitorLeft;
                    if (monitorLeft != nullptr)
                    {
                        const auto range = juce::FloatVectorOperations::findMinAndMax(
                            monitorLeft + outputOffset, samplesThisBlock);
                        inputPeakLeft = std::max(range.getEnd(), -range.getStart());
                    }
                    if (monitorRight != nullptr)
                    {
                        const auto range = juce::FloatVectorOperations::findMinAndMax(
                            monitorRight + outputOffset, samplesThisBlock);
                        inputPeakRight = std::max(range.getEnd(), -range.getStart());
                    }
                    if (track.inputMonitoring && monitorLeft != nullptr)
                    {
                        track.processingBuffer.addFrom(
                            0,
                            0,
                            monitorLeft + outputOffset,
                            samplesThisBlock);
                    }
                    if (track.inputMonitoring && monitorRight != nullptr)
                    {
                        track.processingBuffer.addFrom(
                            1,
                            0,
                            monitorRight + outputOffset,
                            samplesThisBlock);
                    }
                }

                if (transportRunning)
                {
                    for (auto& source : track.sources)
                    {
                        renderSourceBlock(source,
                                          position,
                                          samplesThisBlock,
                                          renderLooping,
                                          snapshot.loopStartSample,
                                          snapshot.loopEndSample);

                        float* sourceChannels[] {
                            source.processingBuffer.getWritePointer(0),
                            source.processingBuffer.getWritePointer(1)
                        };
                        juce::AudioBuffer<float> sourceView(sourceChannels,
                                                            2,
                                                            samplesThisBlock);
                        if (!source.isParentContent)
                            processRuntimeChain(
                                source.runtimeKey,
                                sourceView,
                                nullptr,
                                &source.pluginAutomation,
                                position);
                        applyDelayCompensation(source.processingBuffer,
                                               samplesThisBlock,
                                               source.compensation);

                        if (source.audible)
                        {
                            track.processingBuffer.addFrom(
                                0,
                                0,
                                source.processingBuffer,
                                0,
                                0,
                                samplesThisBlock);
                            track.processingBuffer.addFrom(
                                1,
                                0,
                                source.processingBuffer,
                                1,
                                0,
                                samplesThisBlock);
                        }
                    }
                }

                float* trackChannels[] {
                    track.processingBuffer.getWritePointer(0),
                    track.processingBuffer.getWritePointer(1)
                };
                juce::AudioBuffer<float> trackView(trackChannels,
                                                   2,
                                                   samplesThisBlock);
                auto* trackMidi =
                    track.midiTrackIndex >= 0
                        && track.midiTrackIndex
                            < static_cast<int>(
                                snapshot.midiTracks.size())
                    ? &snapshot.midiTracks[
                           static_cast<std::size_t>(
                               track.midiTrackIndex)]
                           .midi
                    : nullptr;
                processRuntimeChain(track.runtimeKey,
                                    trackView,
                                    &track.sidechains,
                                    &track.pluginAutomation,
                                    position,
                                    trackMidi,
                                    &track.routes);
                const auto publishMeter = [&](bool postFader)
                {
                    if (track.meterIndex < 0
                        || track.meterIndex
                            >= static_cast<int>(meterSlots.size()))
                        return;
                    auto left = 0.0f;
                    auto right = 0.0f;
                    for (int sample = 0; sample < samplesThisBlock; ++sample)
                    {
                        left = std::max(
                            left,
                            std::abs(track.processingBuffer.getSample(
                                0,
                                sample)));
                        right = std::max(
                            right,
                            std::abs(track.processingBuffer.getSample(
                                1,
                                sample)));
                    }
                    auto& meter = meterSlots[static_cast<std::size_t>(
                        track.meterIndex)];
                    if (meter.runtimeKey.load(std::memory_order_acquire) != track.runtimeKey)
                        return;
                    if (postFader)
                    {
                        meter.postFaderLeft.store(left,
                                                  std::memory_order_relaxed);
                        meter.postFaderRight.store(right,
                                                   std::memory_order_relaxed);
                    }
                    else
                    {
                        meter.preFaderLeft.store(std::max(left, inputPeakLeft),
                                                 std::memory_order_relaxed);
                        meter.preFaderRight.store(std::max(right, inputPeakRight),
                                                  std::memory_order_relaxed);
                    }
                };
                publishMeter(false);
                const auto processRoutes = [&](RouteTap tap)
                {
                    for (auto& route : track.routes)
                    {
                        if (route.tap != tap
                            || (route.kind != RouteKind::sidechain
                                && !track.audible))
                            continue;

                        if (route.sourceInsertId.isEmpty())
                        {
                            route.processingBuffer.copyFrom(
                                0,
                                0,
                                track.processingBuffer,
                                0,
                                0,
                                samplesThisBlock);
                            route.processingBuffer.copyFrom(
                                1,
                                0,
                                track.processingBuffer,
                                1,
                                0,
                                samplesThisBlock);
                        }
                        if (!route.gainAutomation.has_value()
                            && !route.panAutomation.has_value()
                            && !route.muteAutomation.has_value())
                        {
                            applyTrackGainAndPan(route.processingBuffer,
                                                 samplesThisBlock,
                                                 route.gain,
                                                 route.pan);
                        }
                        else
                        {
                            for (int sample = 0;
                                 sample < samplesThisBlock;
                                 ++sample)
                            {
                                const auto absoluteSample = position + sample;
                                if (automatedSwitch(
                                        route.muteAutomation,
                                        absoluteSample,
                                        false))
                                {
                                    route.processingBuffer.setSample(
                                        0,
                                        sample,
                                        0.0f);
                                    route.processingBuffer.setSample(
                                        1,
                                        sample,
                                        0.0f);
                                    continue;
                                }
                                const auto gain = automatedVolumeGain(
                                    route.gainAutomation,
                                    absoluteSample,
                                    route.gain);
                                const auto pan = automatedPan(
                                    route.panAutomation,
                                    absoluteSample,
                                    route.pan);
                                auto left =
                                    route.processingBuffer.getSample(
                                        0,
                                        sample);
                                auto right =
                                    route.processingBuffer.getSample(
                                        1,
                                        sample);
                                prepareSingleChannelPan(
                                    left,
                                    right,
                                    pan);
                                route.processingBuffer.setSample(
                                    0,
                                    sample,
                                    left
                                        * gain
                                        * (pan > 0.0f
                                               ? 1.0f - pan
                                               : 1.0f));
                                route.processingBuffer.setSample(
                                    1,
                                    sample,
                                    right
                                        * gain
                                        * (pan < 0.0f
                                               ? 1.0f + pan
                                               : 1.0f));
                            }
                        }
                        applyDelayCompensation(route.processingBuffer,
                                               samplesThisBlock,
                                               route.compensation);

                        if (route.destinationIndex >= 0
                            && route.destinationIndex
                                < static_cast<int>(snapshot.tracks.size()))
                        {
                            auto& destination =
                                snapshot.tracks[                                static_cast<std::size_t>(
                                    route.destinationIndex)];
                            if (!destination.processing)
                                continue;
                            auto* destinationBuffer =
                                &destination.processingBuffer;
                            if (route.kind == RouteKind::sidechain)
                            {
                                if (route.destinationSidechainIndex < 0
                                    || route.destinationSidechainIndex
                                        >= static_cast<int>(
                                            destination.sidechains.size()))
                                    continue;
                                destinationBuffer =
                                    &destination.sidechains[
                                         static_cast<std::size_t>(
                                             route.destinationSidechainIndex)]
                                         .buffer;
                            }
                            destinationBuffer->addFrom(
                                0,
                                0,
                                route.processingBuffer,
                                0,
                                0,
                                samplesThisBlock);
                            destinationBuffer->addFrom(
                                1,
                                0,
                                route.processingBuffer,
                                1,
                                0,
                                samplesThisBlock);
                        }

                        if (route.kind == RouteKind::hardwareOutput)
                        {
                            for (int channel = 0;
                                 channel < route.hardwareChannels;
                                 ++channel)
                            {
                                const auto outputChannel =
                                    route.hardwareFirstChannel + channel;
                                if (outputChannel < 0
                                    || outputChannel >= numOutputChannels
                                    || outputChannelData[outputChannel] == nullptr)
                                    continue;
                                const auto sourceChannel = std::min(channel, 1);
                                for (int sample = 0;
                                     sample < samplesThisBlock;
                                     ++sample)
                                {
                                    outputChannelData[outputChannel]
                                                     [outputOffset + sample]
                                        += route.processingBuffer.getSample(
                                            sourceChannel,
                                            sample);
                                }
                            }
                        }
                    }
                };
                processRoutes(RouteTap::preFader);
                if (!track.volumeAutomation.has_value()
                    && !track.panAutomation.has_value()
                    && !track.muteAutomation.has_value()
                    && !track.polarityAutomation.has_value()
                    && !track.vcaAutomation.has_value())
                {
                    applyTrackGainAndPan(track.processingBuffer,
                                         samplesThisBlock,
                                         track.volumeGain
                                             * track.vcaGain
                                             * (track.polarityInverted
                                                    ? -1.0f
                                                    : 1.0f),
                                         track.pan);
                }
                else
                {
                    for (int sample = 0; sample < samplesThisBlock; ++sample)
                    {
                        const auto absoluteSample = position + sample;
                        if (automatedSwitch(
                                track.muteAutomation,
                                absoluteSample,
                                false))
                        {
                            track.processingBuffer.setSample(0, sample, 0.0f);
                            track.processingBuffer.setSample(1, sample, 0.0f);
                            continue;
                        }
                        const auto gain = automatedVolumeGain(
                            track.volumeAutomation,
                            absoluteSample,
                            track.volumeGain)
                            * automatedVolumeGain(
                                track.vcaAutomation,
                                absoluteSample,
                                track.vcaGain)
                            * (automatedSwitch(
                                   track.polarityAutomation,
                                   absoluteSample,
                                   track.polarityInverted)
                                   ? -1.0f
                                   : 1.0f);
                        const auto pan = automatedPan(
                            track.panAutomation,
                            absoluteSample,
                            track.pan);
                        auto left =
                            track.processingBuffer.getSample(
                                0,
                                sample);
                        auto right =
                            track.processingBuffer.getSample(
                                1,
                                sample);
                        prepareSingleChannelPan(
                            left,
                            right,
                            pan);
                        track.processingBuffer.setSample(
                            0,
                            sample,
                            left
                                * gain
                                * (pan > 0.0f
                                       ? 1.0f - pan
                                       : 1.0f));
                        track.processingBuffer.setSample(
                            1,
                            sample,
                            right
                                * gain
                                * (pan < 0.0f
                                       ? 1.0f + pan
                                       : 1.0f));
                    }
                }
                publishMeter(true);
                processRoutes(RouteTap::postFader);
                applyDelayCompensation(track.processingBuffer,
                                       samplesThisBlock,
                                       track.compensation);
                for (const auto& send : snapshot.hardwareSends)
                {
                    if (send.sourceRuntimeKey != track.runtimeKey)
                        continue;
                    if (send.outputChannel >= 0
                        && send.outputChannel < numOutputChannels
                        && outputChannelData[send.outputChannel] != nullptr)
                    {
                        for (int sample = 0; sample < samplesThisBlock; ++sample)
                        {
                            outputChannelData[send.outputChannel][outputOffset + sample]
                                += track.processingBuffer.getSample(0, sample);
                        }
                    }
                    if (send.outputChannel + 1 < numOutputChannels
                        && outputChannelData[send.outputChannel + 1] != nullptr)
                    {
                        for (int sample = 0; sample < samplesThisBlock; ++sample)
                        {
                            outputChannelData[send.outputChannel + 1][outputOffset + sample]
                                += track.processingBuffer.getSample(1, sample);
                        }
                    }
                }
                if (track.audible && (track.destinationIndex < 0
                    || snapshot.tracks[static_cast<std::size_t>(track.destinationIndex)].processing))
                {
                    auto& destination = track.destinationIndex >= 0
                        ? snapshot.tracks[static_cast<std::size_t>(
                              track.destinationIndex)].processingBuffer
                        : snapshot.masterBuffer;
                    destination.addFrom(0,
                                        0,
                                        track.processingBuffer,
                                        0,
                                        0,
                                        samplesThisBlock);
                    destination.addFrom(1,
                                        0,
                                        track.processingBuffer,
                                        1,
                                        0,
                                        samplesThisBlock);
                }
            }

            float* masterChannels[] {
                snapshot.masterBuffer.getWritePointer(0),
                snapshot.masterBuffer.getWritePointer(1)
            };
            juce::AudioBuffer<float> masterView(masterChannels,
                                                2,
                                                samplesThisBlock);
            processRuntimeChain(
                snapshot.masterRuntimeKey,
                masterView,
                nullptr,
                &snapshot.masterPluginAutomation,
                position);
            if (snapshot.masterAudible)
            {
                if (!snapshot.masterVolumeAutomation.has_value()
                    && !snapshot.masterPanAutomation.has_value()
                    && !snapshot.masterMuteAutomation.has_value()
                    && !snapshot.masterPolarityAutomation.has_value())
                {
                    applyTrackGainAndPan(snapshot.masterBuffer,
                                         samplesThisBlock,
                                         snapshot.masterGain
                                             * (snapshot.masterPolarityInverted
                                                    ? -1.0f
                                                    : 1.0f),
                                         snapshot.masterPan);
                }
                else
                {
                    for (int sample = 0; sample < samplesThisBlock; ++sample)
                    {
                        const auto absoluteSample = position + sample;
                        if (automatedSwitch(
                                snapshot.masterMuteAutomation,
                                absoluteSample,
                                false))
                        {
                            snapshot.masterBuffer.setSample(0, sample, 0.0f);
                            snapshot.masterBuffer.setSample(1, sample, 0.0f);
                            continue;
                        }
                        const auto gain = automatedVolumeGain(
                            snapshot.masterVolumeAutomation,
                            absoluteSample,
                            snapshot.masterGain)
                            * (automatedSwitch(
                                   snapshot.masterPolarityAutomation,
                                   absoluteSample,
                                   snapshot.masterPolarityInverted)
                                   ? -1.0f
                                   : 1.0f);
                        const auto pan = automatedPan(
                            snapshot.masterPanAutomation,
                            absoluteSample,
                            snapshot.masterPan);
                        auto left =
                            snapshot.masterBuffer.getSample(
                                0,
                                sample);
                        auto right =
                            snapshot.masterBuffer.getSample(
                                1,
                                sample);
                        prepareSingleChannelPan(
                            left,
                            right,
                            pan);
                        snapshot.masterBuffer.setSample(
                            0,
                            sample,
                            left
                                * gain
                                * (pan > 0.0f
                                       ? 1.0f - pan
                                       : 1.0f));
                        snapshot.masterBuffer.setSample(
                            1,
                            sample,
                            right
                                * gain
                                * (pan < 0.0f
                                       ? 1.0f + pan
                                       : 1.0f));
                    }
                }
            }
            else
                snapshot.masterBuffer.clear();

            snapshot.controlRoomBuffer.clear(0, 0, samplesThisBlock);
            snapshot.controlRoomBuffer.clear(1, 0, samplesThisBlock);
            if (snapshot.controlRoomEnabled)
            {
                snapshot.controlRoomBuffer.copyFrom(
                    0,
                    0,
                    snapshot.masterBuffer,
                    0,
                    0,
                    samplesThisBlock);
                snapshot.controlRoomBuffer.copyFrom(
                    1,
                    0,
                    snapshot.masterBuffer,
                    1,
                    0,
                    samplesThisBlock);
                if (snapshot.controlRoomMono)
                {
                    for (int sample = 0; sample < samplesThisBlock; ++sample)
                    {
                        const auto mono = (snapshot.controlRoomBuffer.getSample(
                                               0,
                                               sample)
                                           + snapshot.controlRoomBuffer.getSample(
                                               1,
                                               sample))
                            * 0.5f;
                        snapshot.controlRoomBuffer.setSample(0, sample, mono);
                        snapshot.controlRoomBuffer.setSample(1, sample, mono);
                    }
                }
                processRuntimeChain(snapshot.controlRoomRuntimeKey,
                                    snapshot.controlRoomBuffer,
                                    nullptr,
                                    &snapshot.controlRoomPluginAutomation,
                                    position);
                if (!snapshot.controlRoomVolumeAutomation.has_value()
                    && !snapshot.controlRoomPanAutomation.has_value()
                    && !snapshot.controlRoomMuteAutomation.has_value()
                    && !snapshot.controlRoomDimAutomation.has_value()
                    && !snapshot.controlRoomPolarityAutomation.has_value())
                {
                    if (snapshot.controlRoomMuted)
                        snapshot.controlRoomBuffer.clear();
                    else
                        applyTrackGainAndPan(
                            snapshot.controlRoomBuffer,
                            samplesThisBlock,
                            snapshot.controlRoomGain
                                * (snapshot.controlRoomDimmed
                                       ? snapshot.controlRoomDimGain
                                       : 1.0f)
                                * (snapshot.controlRoomPolarityInverted
                                       ? -1.0f
                                       : 1.0f),
                            snapshot.controlRoomPan);
                }
                else
                {
                    for (int sample = 0;
                         sample < samplesThisBlock;
                         ++sample)
                    {
                        const auto absoluteSample =
                            position + sample;
                        if (automatedSwitch(
                                snapshot.controlRoomMuteAutomation,
                                absoluteSample,
                                snapshot.controlRoomMuted))
                        {
                            snapshot.controlRoomBuffer.setSample(
                                0,
                                sample,
                                0.0f);
                            snapshot.controlRoomBuffer.setSample(
                                1,
                                sample,
                                0.0f);
                            continue;
                        }
                        const auto dimmed = automatedSwitch(
                            snapshot.controlRoomDimAutomation,
                            absoluteSample,
                            snapshot.controlRoomDimmed);
                        const auto gain = automatedVolumeGain(
                            snapshot.controlRoomVolumeAutomation,
                            absoluteSample,
                            snapshot.controlRoomGain)
                            * (dimmed
                                   ? snapshot.controlRoomDimGain
                                   : 1.0f)
                            * (automatedSwitch(
                                   snapshot.controlRoomPolarityAutomation,
                                   absoluteSample,
                                   snapshot.controlRoomPolarityInverted)
                                   ? -1.0f
                                   : 1.0f);
                        const auto pan = automatedPan(
                            snapshot.controlRoomPanAutomation,
                            absoluteSample,
                            snapshot.controlRoomPan);
                        auto left =
                            snapshot.controlRoomBuffer.getSample(
                                0,
                                sample);
                        auto right =
                            snapshot.controlRoomBuffer.getSample(
                                1,
                                sample);
                        prepareSingleChannelPan(
                            left,
                            right,
                            pan);
                        snapshot.controlRoomBuffer.setSample(
                            0,
                            sample,
                            left
                                * gain
                                * (pan > 0.0f
                                       ? 1.0f - pan
                                       : 1.0f));
                        snapshot.controlRoomBuffer.setSample(
                            1,
                            sample,
                            right
                                * gain
                                * (pan < 0.0f
                                       ? 1.0f + pan
                                       : 1.0f));
                    }
                }
            }

            snapshot.clickBuffer.clear(0, 0, samplesThisBlock);
            snapshot.clickBuffer.clear(1, 0, samplesThisBlock);
            if (transportRunning
                && metronomeEnabled.load(std::memory_order_relaxed))
            {
                for (int sample = 0; sample < samplesThisBlock; ++sample)
                {
                    float clickLeft = 0.0f;
                    float clickRight = 0.0f;
                    auto clickPosition = position + sample;
                    if (renderLooping)
                        clickPosition = wrapLoopPosition(
                            clickPosition,
                            snapshot.loopStartSample,
                            snapshot.loopEndSample);
                    if (renderingRecording
                        || renderLooping
                        || clickPosition < snapshot.contentLengthSamples)
                        addMetronome(snapshot, clickPosition, clickLeft, clickRight);
                    snapshot.clickBuffer.setSample(0, sample, clickLeft);
                    snapshot.clickBuffer.setSample(1, sample, clickRight);
                }
            }
            applyDelayCompensation(snapshot.clickBuffer,
                                   samplesThisBlock,
                                   snapshot.clickCompensation);

            for (int sample = 0; sample < samplesThisBlock; ++sample)
            {
                if (outputChannelData[0] != nullptr)
                    outputChannelData[0][outputOffset + sample]
                        += snapshot.masterBuffer.getSample(0, sample);
                if (numOutputChannels > 1 && outputChannelData[1] != nullptr)
                    outputChannelData[1][outputOffset + sample]
                        += snapshot.masterBuffer.getSample(1, sample);

                const auto clickOutput = snapshot.metronomeOutputChannel;
                if (clickOutput >= 0
                    && clickOutput < numOutputChannels
                    && outputChannelData[clickOutput] != nullptr)
                {
                    outputChannelData[clickOutput][outputOffset + sample]
                        += snapshot.clickBuffer.getSample(0, sample);
                }
                if (clickOutput + 1 < numOutputChannels
                    && outputChannelData[clickOutput + 1] != nullptr)
                {
                    outputChannelData[clickOutput + 1][outputOffset + sample]
                        += snapshot.clickBuffer.getSample(1, sample);
                }

                if (snapshot.controlRoomEnabled)
                {
                    const auto controlOutput =
                        snapshot.controlRoomOutputChannel;
                    if (controlOutput >= 0
                        && controlOutput < numOutputChannels
                        && outputChannelData[controlOutput] != nullptr)
                    {
                        outputChannelData[controlOutput][outputOffset + sample]
                            += snapshot.controlRoomBuffer.getSample(0, sample);
                    }
                    if (controlOutput + 1 < numOutputChannels
                        && outputChannelData[controlOutput + 1] != nullptr)
                    {
                        outputChannelData[controlOutput + 1]
                                         [outputOffset + sample]
                            += snapshot.controlRoomBuffer.getSample(1, sample);
                    }
                }
            }

            if (transportRunning)
                position += samplesThisBlock;
            outputOffset += samplesThisBlock;
            if (transportRunning
                && recordingTransportEnd >= 0
                && position >= recordingTransportEnd)
            {
                position = recordingTransportEnd;
                playing.store(false, std::memory_order_release);
                requestMidiNoteTermination();
                break;
            }
            if (transportRunning
                && renderLooping
                && position >= snapshot.loopEndSample)
            {
                requestMidiNoteTermination();
                position = wrapLoopPosition(
                    position,
                    snapshot.loopStartSample,
                    snapshot.loopEndSample);
            }
        }

        playheadSample.store(position, std::memory_order_release);
        for (;;)
        {
            const auto currentPair =
                activeRenderPair.load(std::memory_order_acquire);
            const auto currentSnapshotIndex = static_cast<int>(
                (currentPair >> 2) & 0x3);
            if (currentSnapshotIndex == snapshotIndex)
                break;
            snapshotReaders[
                static_cast<std::size_t>(
                    currentSnapshotIndex)].fetch_add(
                1,
                std::memory_order_seq_cst);
            if (currentPair
                == activeRenderPair.load(
                    std::memory_order_acquire))
            {
                mergeSnapshotTransitionHandoffs(
                    snapshots[static_cast<std::size_t>(
                        currentSnapshotIndex)],
                    snapshotIndex,
                    1);
                snapshotReaders[
                    static_cast<std::size_t>(
                        currentSnapshotIndex)].fetch_sub(
                    1,
                    std::memory_order_seq_cst);
                break;
            }
            snapshotReaders[
                static_cast<std::size_t>(
                    currentSnapshotIndex)].fetch_sub(
                1,
                std::memory_order_seq_cst);
        }
    }

    if (calibrationBlockActive)
    {
        const auto outputChannel = calibrationOutputChannel.load(
            std::memory_order_relaxed);
        if (calibrationElapsed == 0
            && outputChannel < numOutputChannels
            && outputChannelData[outputChannel] != nullptr)
            outputChannelData[outputChannel][0] += 0.8f;

        const auto elapsed = calibrationElapsed + numSamples;
        calibrationSamplesElapsed.store(elapsed, std::memory_order_relaxed);
        if (calibrationActive.load(std::memory_order_acquire)
            && elapsed >= static_cast<std::int64_t>(currentSampleRate() * 2.0))
        {
            calibrationLatencySamples.store(-1, std::memory_order_release);
            calibrationActive.store(false, std::memory_order_release);
            calibrationResultReady.store(true, std::memory_order_release);
        }
    }

    const auto clampHardwareOutput = !offlineRenderCallback;
    for (int sample = 0; sample < numSamples; ++sample)
    {
        for (int channel = 0; channel < numOutputChannels; ++channel)
        {
            if (outputChannelData[channel] == nullptr)
                continue;
            if (clampHardwareOutput)
                outputChannelData[channel][sample] = juce::jlimit(
                    -1.0f,
                    1.0f,
                    outputChannelData[channel][sample]);
            if (channel == 0)
                leftPeakValue = std::max(leftPeakValue,
                                         std::abs(outputChannelData[channel][sample]));
            else if (channel == 1)
                rightPeakValue = std::max(rightPeakValue,
                                          std::abs(outputChannelData[channel][sample]));
        }
    }

    outputLeftPeak.store(leftPeakValue, std::memory_order_relaxed);
    outputRightPeak.store(rightPeakValue, std::memory_order_relaxed);
}

void StudioAudioEngine::audioDeviceAboutToStart(juce::AudioIODevice* device)
{
    softwareMidiGeneration.fetch_add(1, std::memory_order_acq_rel);
    const auto nextSampleRate =
        device != nullptr ? device->getCurrentSampleRate() : 48000.0;
    sampleRate.store(nextSampleRate,
                     std::memory_order_release);
    midiCollector.reset(nextSampleRate);
    deviceBlockSize.store(device != nullptr ? device->getCurrentBufferSizeSamples() : 512,
                          std::memory_order_release);
    physicalInputToCallbackChannel.fill(-1);
    physicalOutputToCallbackChannel.fill(-1);
    physicalInputChannelCount = 0;
    physicalOutputChannelCount = 0;

    if (device == nullptr)
        return;

    physicalInputChannelCount = std::min(
        device->getInputChannelNames().size(),
        maximumHardwareAudioChannels);
    physicalOutputChannelCount = std::min(
        device->getOutputChannelNames().size(),
        maximumHardwareAudioChannels);
    const auto activeInputs = device->getActiveInputChannels();
    const auto activeOutputs = device->getActiveOutputChannels();
    for (auto channel = 0; channel < physicalInputChannelCount; ++channel)
    {
        physicalInputToCallbackChannel[
            static_cast<std::size_t>(channel)]
            = callbackChannelIndex(activeInputs, channel);
    }
    for (auto channel = 0; channel < physicalOutputChannelCount; ++channel)
    {
        physicalOutputToCallbackChannel[
            static_cast<std::size_t>(channel)]
            = callbackChannelIndex(activeOutputs, channel);
    }
}

void StudioAudioEngine::audioDeviceStopped()
{
    playing.store(false, std::memory_order_release);
    softwareMidiGeneration.fetch_add(1, std::memory_order_acq_rel);
    requestMidiNoteTermination();
    midiCollector.reset(currentSampleRate());
    outputLeftPeak.store(0.0f, std::memory_order_relaxed);
    outputRightPeak.store(0.0f, std::memory_order_relaxed);
    physicalInputChannelCount = 0;
    physicalOutputChannelCount = 0;
}

void StudioAudioEngine::audioDeviceError(const juce::String& errorMessage)
{
    logError("audio.device", errorMessage);
}
}
