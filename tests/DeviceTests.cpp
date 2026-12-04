#include "TestHarness.h"
#include "TestSuites.h"

#include "audio/StudioAudioDeviceManager.h"
#include "devices/DeviceRegistry.h"
#include "audio/StudioAudioEngine.h"
#include "model/ProjectModel.h"

namespace
{
void setParameter(juce::AudioProcessor& processor,
                  const juce::String& id,
                  float normalized)
{
    for (auto* parameter : processor.getParameters())
    {
        const auto* identified =
            dynamic_cast<juce::AudioProcessorParameterWithID*>(parameter);
        if (identified != nullptr && identified->paramID == id)
        {
            parameter->setValueNotifyingHost(normalized);
            return;
        }
    }
}

juce::AudioBuffer<float> constantBuffer(float value, int samples = 256)
{
    juce::AudioBuffer<float> buffer(2, samples);
    for (int channel = 0; channel < buffer.getNumChannels(); ++channel)
        for (int sample = 0; sample < samples; ++sample)
            buffer.setSample(channel, sample, value);
    return buffer;
}
}

void deviceTests()
{
    expect(studio::preferredAsioDeviceName({}).isEmpty(),
           "An empty ASIO driver list has no preferred device.");

    const juce::StringArray asioDrivers {
        "ASIO4ALL v2",
        "Generic Low Latency ASIO Driver",
        "Focusrite USB ASIO"
    };
    expect(studio::preferredAsioDeviceName(asioDrivers)
               == "Focusrite USB ASIO",
           "A native ASIO driver is preferred over compatibility wrappers.");
    const auto orderedAsioDrivers =
        studio::orderedAsioDeviceNames(asioDrivers);
    expect(orderedAsioDrivers.size() == 3
               && orderedAsioDrivers[0] == "Focusrite USB ASIO"
               && orderedAsioDrivers[1] == "ASIO4ALL v2"
               && orderedAsioDrivers[2]
                    == "Generic Low Latency ASIO Driver",
           "Native ASIO drivers are tried before compatibility wrappers.");

    const juce::StringArray multipleNativeAsioDrivers {
        "Focusrite Thunderbolt ASIO",
        "ASIO4ALL v2",
        "Focusrite USB ASIO"
    };
    const auto orderedNativeAsioDrivers =
        studio::orderedAsioDeviceNames(multipleNativeAsioDrivers);
    expect(orderedNativeAsioDrivers.size() == 3
               && orderedNativeAsioDrivers[0]
                    == "Focusrite Thunderbolt ASIO"
               && orderedNativeAsioDrivers[1]
                    == "Focusrite USB ASIO"
               && orderedNativeAsioDrivers[2] == "ASIO4ALL v2",
           "Every native ASIO driver is tried before fallback wrappers.");
    const auto retryOrderedAsioDrivers =
        studio::orderedAsioDeviceNames(
            multipleNativeAsioDrivers,
            "Focusrite Thunderbolt ASIO");
    expect(retryOrderedAsioDrivers.size() == 3
               && retryOrderedAsioDrivers[0]
                    == "Focusrite USB ASIO"
               && retryOrderedAsioDrivers[1] == "ASIO4ALL v2"
               && retryOrderedAsioDrivers[2]
                    == "Focusrite Thunderbolt ASIO",
           "A failed saved ASIO driver is retried after other candidates.");

    const juce::StringArray wrapperOnly { "ASIO4ALL v2" };
    expect(studio::preferredAsioDeviceName(wrapperOnly) == "ASIO4ALL v2",
           "A compatibility wrapper remains usable when it is the only ASIO driver.");

    const juce::StringArray nativeDrivers {
        "RME Fireface USB",
        "Focusrite USB ASIO"
    };
    expect(studio::preferredAsioDeviceName(nativeDrivers)
               == "RME Fireface USB",
           "The first native ASIO driver remains the default.");

    const auto focusriteSetup =
        studio::preferredAsioDeviceSetup("Focusrite USB ASIO");
    expect(focusriteSetup.inputDeviceName == "Focusrite USB ASIO"
               && focusriteSetup.outputDeviceName
                    == "Focusrite USB ASIO",
           "ASIO uses the same hardware device for input and output.");
    expect(!focusriteSetup.useDefaultInputChannels
               && focusriteSetup.inputChannels
                      .countNumberOfSetBits()
                    == studio::maximumHardwareAudioChannels,
           "All ASIO hardware inputs are active by default.");
    expect(!focusriteSetup.useDefaultOutputChannels
               && focusriteSetup.outputChannels
                      .countNumberOfSetBits()
                    == 2,
           "ASIO starts with a stereo hardware output.");

    const std::vector<studio::AudioDeviceTypeAvailability>
        fallbackDeviceTypes {
            { "ASIO", false, false },
            { "Windows Audio", true, true },
            { "Windows Audio (Exclusive Mode)", true, true }
        };
    expect(studio::preferredAvailableAudioDeviceType(
               "ASIO",
               fallbackDeviceTypes)
               == "Windows Audio",
           "Settings switch from empty ASIO to an input-capable backend.");

    const std::vector<studio::AudioDeviceTypeAvailability>
        availableAsioDeviceTypes {
            { "ASIO", true, true },
            { "Windows Audio", true, true }
        };
    expect(studio::preferredAvailableAudioDeviceType(
               "ASIO",
               availableAsioDeviceTypes)
               == "ASIO",
           "Settings retain ASIO when a driver is available.");
    expect(studio::preferredAvailableAudioDeviceType(
               "ASIO",
               availableAsioDeviceTypes,
               false)
               == "Windows Audio",
           "Settings do not automatically reopen ASIO when no device is active.");
    const std::vector<studio::AudioDeviceTypeAvailability> noWindowsEndpoints {
        { "ASIO", true, true },
        { "Windows Audio", false, false }
    };
    expect(studio::preferredAvailableAudioDeviceType(
               {},
               noWindowsEndpoints,
               false)
               == "Windows Audio",
           "Safe Settings remain usable without loading ASIO when Windows endpoints are absent.");

    const std::vector<studio::AudioDeviceTypeAvailability>
        inputOnlyDeviceTypes {
            { "ASIO", false, false },
            { "Virtual Microphone", true, false }
        };
    expect(studio::preferredAvailableAudioDeviceType(
               {},
               inputOnlyDeviceTypes)
               == "Virtual Microphone",
           "Settings can select an input-only device type.");

    const std::vector<studio::AudioDeviceTypeAvailability>
        windowsFallbackTypes {
            { "ASIO", true, true },
            { "DirectSound", true, true },
            { "Windows Audio (Exclusive Mode)", false, true },
            { "Windows Audio", false, true },
            { "Virtual Microphone", true, false }
        };
    const auto fallbackOrder =
        studio::windowsFallbackDeviceTypeOrder(windowsFallbackTypes);
    expect(fallbackOrder.size() == 3
               && fallbackOrder[0] == "Windows Audio"
               && fallbackOrder[1] == "DirectSound"
               && fallbackOrder[2] == "Windows Audio (Exclusive Mode)",
           "Windows fallback tries Windows Audio first, skips ASIO and "
           "input-only types, and keeps output-only backends for playback.");
    expect(studio::windowsFallbackDeviceTypeOrder(
               { { "ASIO", true, true } })
               .isEmpty(),
           "Windows fallback never retries ASIO.");

    juce::BigInteger firstInputOnly;
    firstInputOnly.setBit(0);
    const auto guitarInput =
        studio::inputChannelsIncluding(firstInputOnly, 2, 1, 1);
    expect(guitarInput.has_value()
               && (*guitarInput)[0]
               && (*guitarInput)[1]
               && guitarInput->countNumberOfSetBits() == 2,
           "Selecting input 2 enables it while keeping active inputs.");
    expect(!studio::inputChannelsIncluding(firstInputOnly, 2, 1, 2)
                .has_value()
               && !studio::inputChannelsIncluding(firstInputOnly, 2, -1, 1)
                       .has_value()
               && !studio::inputChannelsIncluding(firstInputOnly, 0, 0, 1)
                       .has_value(),
           "Inputs outside the device channel range are rejected.");

    juce::BigInteger sparseChannels;
    sparseChannels.setBit(0);
    sparseChannels.setBit(2);
    sparseChannels.setBit(5);
    expect(studio::callbackChannelIndex(sparseChannels, 0) == 0
               && studio::callbackChannelIndex(sparseChannels, 2) == 1
               && studio::callbackChannelIndex(sparseChannels, 5) == 2,
           "Sparse hardware channels map to compact audio callbacks.");
    expect(studio::callbackChannelIndex(sparseChannels, 1) == -1
               && studio::callbackChannelIndex(sparseChannels, -1) == -1,
           "Inactive hardware channels are absent from audio callbacks.");

    const auto descriptors = studio::DeviceRegistry::descriptors();
    expect(descriptors.size() == 13,
           "The bundled registry contains the Phase 3 utilities and Phase 4 composition devices.");

    juce::MidiBuffer midi;
    auto gain = studio::DeviceRegistry::create("studio.device.gain");
    expect(gain != nullptr, "Gain device can be created.");
    gain->prepareToPlay(48000.0, 256);
    setParameter(*gain, "gain", 0.75f);
    auto gainAudio = constantBuffer(0.25f);
    gain->processBlock(gainAudio, midi);
    expect(gainAudio.getSample(0, 32) > 0.45f,
           "Gain device applies positive gain.");

    auto polarity = studio::DeviceRegistry::create("studio.device.polarity");
    polarity->prepareToPlay(48000.0, 256);
    setParameter(*polarity, "invert", 1.0f);
    auto polarityAudio = constantBuffer(0.25f);
    polarity->processBlock(polarityAudio, midi);
    expect(polarityAudio.getSample(0, 32) < -0.24f,
           "Polarity device inverts signal.");

    auto delay = studio::DeviceRegistry::create("studio.device.delay");
    delay->prepareToPlay(48000.0, 256);
    setParameter(*delay, "samples", 10.0f / 96000.0f);
    juce::AudioBuffer<float> delayAudio(2, 64);
    delayAudio.clear();
    delayAudio.setSample(0, 0, 1.0f);
    delayAudio.setSample(1, 0, 1.0f);
    delay->processBlock(delayAudio, midi);
    expect(std::abs(delayAudio.getSample(0, 10) - 1.0f) < 0.0001f,
           "Delay device moves an impulse by the requested samples.");

    auto gate = studio::DeviceRegistry::create("studio.device.gate");
    gate->prepareToPlay(48000.0, 256);
    auto gateAudio = constantBuffer(0.00001f);
    gate->processBlock(gateAudio, midi);
    expect(std::abs(gateAudio.getSample(0, 200)) < 0.000001f,
           "Noise gate closes on sub-threshold signal.");

    auto compressor = studio::DeviceRegistry::create("studio.device.compressor");
    compressor->prepareToPlay(48000.0, 256);
    auto transparentAudio = constantBuffer(0.1f);
    compressor->processBlock(transparentAudio, midi);
    expect(transparentAudio.getSample(0, 0) > 0.095f,
           "Compressor reset starts at unity gain.");
    compressor->reset();
    auto compressorAudio = constantBuffer(0.9f);
    compressor->processBlock(compressorAudio, midi);
    expect(compressorAudio.getSample(0, 200) < 0.8f,
           "Compressor reduces high-level signal.");
    auto compressorLayout = compressor->getBusesLayout();
    compressorLayout.inputBuses.set(1, juce::AudioChannelSet::stereo());
    expect(compressor->setBusesLayout(compressorLayout),
           "Compressor enables a stereo sidechain bus.");
    compressor->reset();
    juce::AudioBuffer<float> sidechainAudio(4, 256);
    for (int sample = 0; sample < sidechainAudio.getNumSamples(); ++sample)
    {
        sidechainAudio.setSample(0, sample, 0.1f);
        sidechainAudio.setSample(1, sample, 0.1f);
        sidechainAudio.setSample(2, sample, 1.0f);
        sidechainAudio.setSample(3, sample, 1.0f);
    }
    compressor->processBlock(sidechainAudio, midi);
    expect(sidechainAudio.getSample(0, 200) < 0.09f,
           "Compressor responds to its external sidechain.");

    auto limiter = studio::DeviceRegistry::create("studio.device.limiter");
    limiter->prepareToPlay(48000.0, 256);
    auto limiterAudio = constantBuffer(1.5f);
    limiter->processBlock(limiterAudio, midi);
    expect(std::abs(limiterAudio.getSample(0, 200)) <= 0.99f,
           "True-peak limiter respects its ceiling.");
    auto limiterWhole = studio::DeviceRegistry::create("studio.device.limiter");
    auto limiterSplit = studio::DeviceRegistry::create("studio.device.limiter");
    limiterWhole->prepareToPlay(48000.0, 512);
    limiterSplit->prepareToPlay(48000.0, 256);
    juce::AudioBuffer<float> whole(2, 512);
    juce::AudioBuffer<float> firstHalf(2, 256);
    juce::AudioBuffer<float> secondHalf(2, 256);
    for (int channel = 0; channel < 2; ++channel)
    {
        for (int sample = 0; sample < 512; ++sample)
            whole.setSample(channel, sample, sample < 128 ? 1.5f : 0.2f);
        firstHalf.copyFrom(channel, 0, whole, channel, 0, 256);
        secondHalf.copyFrom(channel, 0, whole, channel, 256, 256);
    }
    limiterWhole->processBlock(whole, midi);
    limiterSplit->processBlock(firstHalf, midi);
    limiterSplit->processBlock(secondHalf, midi);
    expect(std::abs(whole.getSample(0, 256)
                    - secondHalf.getSample(0, 0))
               < 0.0001f,
           "Limiter release state is independent of host block boundaries.");
    auto samplePeakLimiter =
        studio::DeviceRegistry::create("studio.device.limiter");
    auto truePeakLimiter =
        studio::DeviceRegistry::create("studio.device.limiter");
    samplePeakLimiter->prepareToPlay(48000.0, 256);
    truePeakLimiter->prepareToPlay(48000.0, 256);
    setParameter(*samplePeakLimiter, "truePeak", 0.0f);
    juce::AudioBuffer<float> samplePeakSignal(2, 256);
    juce::AudioBuffer<float> truePeakSignal(2, 256);
    for (int channel = 0; channel < 2; ++channel)
    {
        for (int sample = 0; sample < 256; ++sample)
        {
            const auto value = static_cast<float>(
                std::sin(
                    juce::MathConstants<double>::twoPi
                        * 12000.0
                        * static_cast<double>(sample)
                        / 48000.0
                    + juce::MathConstants<double>::pi * 0.25));
            samplePeakSignal.setSample(channel, sample, value);
            truePeakSignal.setSample(channel, sample, value);
        }
    }
    samplePeakLimiter->processBlock(samplePeakSignal, midi);
    truePeakLimiter->processBlock(truePeakSignal, midi);
    expect(truePeakSignal.getMagnitude(0, 32, 192)
               < samplePeakSignal.getMagnitude(0, 32, 192) - 0.01f,
           "True-peak detection catches inter-sample peaks hidden below the sample ceiling.");

    auto equalizer = studio::DeviceRegistry::create("studio.device.eq");
    equalizer->prepareToPlay(48000.0, 256);
    auto eqAudio = constantBuffer(0.2f);
    setParameter(*equalizer, "midGain", 1.0f);
    equalizer->processBlock(eqAudio, midi);
    expect(std::isfinite(eqAudio.getSample(0, 200))
               && std::abs(eqAudio.getSample(0, 200) - 0.2f) > 0.0001f,
           "Parametric EQ performs finite filtering.");

    auto reverb = studio::DeviceRegistry::create("studio.device.reverb");
    reverb->prepareToPlay(48000.0, 256);
    juce::AudioBuffer<float> reverbAudio(2, 256);
    reverbAudio.clear();
    reverbAudio.setSample(0, 0, 1.0f);
    reverbAudio.setSample(1, 0, 1.0f);
    reverb->processBlock(reverbAudio, midi);
    auto tailEnergy = 0.0f;
    for (int block = 0; block < 20; ++block)
    {
        reverbAudio.clear();
        reverb->processBlock(reverbAudio, midi);
        for (int sample = 0; sample < reverbAudio.getNumSamples(); ++sample)
            tailEnergy += std::abs(reverbAudio.getSample(0, sample));
    }
    expect(tailEnergy > 0.01f,
           "Algorithmic reverb produces a tail.");

    auto generator = studio::DeviceRegistry::create("studio.device.generator");
    generator->prepareToPlay(48000.0, 256);
    juce::AudioBuffer<float> generatedA(2, 256);
    generatedA.clear();
    generator->processBlock(generatedA, midi);
    generator->reset();
    juce::AudioBuffer<float> generatedB(2, 256);
    generatedB.clear();
    generator->processBlock(generatedB, midi);
    expect(std::abs(generatedA.getSample(0, 100)
                    - generatedB.getSample(0, 100))
               < 0.000001f,
           "Signal generator reset is deterministic.");

    auto tuner = studio::DeviceRegistry::create("studio.device.tuner");
    tuner->prepareToPlay(48000.0, 2048);
    juce::AudioBuffer<float> tunerAudio(2, 2048);
    for (int sample = 0; sample < tunerAudio.getNumSamples(); ++sample)
    {
        const auto signal = static_cast<float>(
            std::sin(juce::MathConstants<double>::twoPi
                     * 440.0
                     * static_cast<double>(sample)
                     / 48000.0));
        tunerAudio.setSample(0, sample, signal);
        tunerAudio.setSample(1, sample, signal);
    }
    tuner->processBlock(tunerAudio, midi);
    expect(std::abs(studio::DeviceRegistry::meterValue(*tuner, "frequency")
                    - 440.0)
               < 5.0,
           "Tuner detects a 440 Hz test tone.");
    tuner->reset();
    juce::AudioBuffer<float> lowTunerAudio(2, 256);
    auto lowPhase = 0.0;
    for (int block = 0; block < 40; ++block)
    {
        for (int sample = 0; sample < lowTunerAudio.getNumSamples(); ++sample)
        {
            const auto signal = static_cast<float>(std::sin(lowPhase));
            lowPhase += juce::MathConstants<double>::twoPi
                * 82.406889
                / 48000.0;
            lowTunerAudio.setSample(0, sample, signal);
            lowTunerAudio.setSample(1, sample, signal);
        }
        tuner->processBlock(lowTunerAudio, midi);
    }
    expect(std::abs(studio::DeviceRegistry::meterValue(*tuner, "frequency")
                    - 82.406889)
               < 2.0,
           "Tuner detects guitar low E across small host blocks.");

    juce::MemoryBlock state;
    compressor->getStateInformation(state);
    expect(!state.isEmpty(),
           "Bundled device state is persistent.");

    auto project = studio::Project::createDefault();
    studio::StudioAudioEngine engine;
    studio::StudioAudioEngine::PluginRuntimeRequest request;
    request.trackId = project.tracks.front().id;
    request.insertId = juce::Uuid().toString();
    request.name = "Gain";
    request.deviceIdentifier = "studio.device.gain";
    request.bridgeMode = studio::PluginBridgeMode::trustedInProcess;
    expect(engine.updateProject(project, { request }).wasOk(),
           "Bundled device runtime request is accepted.");
    for (int attempt = 0;
         attempt < 100 && engine.pluginRuntimeTransitionPending();
         ++attempt)
        juce::Thread::sleep(10);
    const auto statuses = engine.pluginRuntimeStatuses();
    expect(!statuses.empty()
               && statuses.front().state
                      == studio::StudioAudioEngine::PluginRuntimeStatus::State::ready
               && statuses.front().message.containsIgnoreCase("device"),
           "Bundled devices activate in the standard insert runtime.");

    studio::PluginInsert generatorInsert;
    generatorInsert.pluginIdentifier = "studio.device.generator";
    generatorInsert.name = "Signal Generator";
    generatorInsert.format = "Studio Duo";
    generatorInsert.bundledDevice = true;
    generatorInsert.bridgeMode = studio::PluginBridgeMode::trustedInProcess;
    auto renderProject = studio::Project::createDefault();
    renderProject.tracks.front().inserts.push_back(generatorInsert);
    studio::StudioAudioEngine::PluginRuntimeRequest generatorRequest;
    generatorRequest.trackId = renderProject.tracks.front().id;
    generatorRequest.insertId = generatorInsert.id;
    generatorRequest.name = generatorInsert.name;
    generatorRequest.deviceIdentifier = generatorInsert.pluginIdentifier;
    generatorRequest.bridgeMode =
        studio::PluginBridgeMode::trustedInProcess;
    juce::AudioBuffer<float> rendered;
    expect(engine.renderToBuffer(
               renderProject,
               rendered,
               48000.0,
               { generatorRequest })
               .wasOk(),
           "Bundled devices render through the playback processor graph.");
    expect(rendered.getMagnitude(0, 0, 512) > 0.01f,
           "Plugin-inclusive rendering includes bundled DSP output.");

    auto failedRenderProject = studio::Project::createDefault();
    studio::PluginInsert unavailableInsert;
    unavailableInsert.pluginIdentifier = "studio.device.unavailable";
    unavailableInsert.name = "Unavailable Device";
    unavailableInsert.format = "Studio Duo";
    unavailableInsert.bundledDevice = true;
    unavailableInsert.bridgeMode = studio::PluginBridgeMode::trustedInProcess;
    failedRenderProject.tracks.front().inserts.push_back(unavailableInsert);

    studio::StudioAudioEngine::PluginRuntimeRequest unavailableRequest;
    unavailableRequest.trackId = failedRenderProject.tracks.front().id;
    unavailableRequest.insertId = unavailableInsert.id;
    unavailableRequest.name = unavailableInsert.name;
    unavailableRequest.deviceIdentifier = unavailableInsert.pluginIdentifier;
    unavailableRequest.bridgeMode =
        studio::PluginBridgeMode::trustedInProcess;
    studio::StudioAudioEngine recoveryEngine;
    expect(recoveryEngine.updateProject(
               failedRenderProject,
               { unavailableRequest })
               .wasOk(),
           "The live project accepts a recoverable failed processor.");
    for (int attempt = 0;
         attempt < 100 && recoveryEngine.pluginRuntimeTransitionPending();
         ++attempt)
        juce::Thread::sleep(10);
    juce::AudioBuffer<float> failedRender;
    expect(recoveryEngine.renderToBuffer(
               failedRenderProject,
               failedRender,
               44100.0,
               { unavailableRequest })
               .failed(),
           "Unavailable processors fail plugin-inclusive rendering.");
    for (int attempt = 0;
         attempt < 100 && recoveryEngine.pluginRuntimeTransitionPending();
         ++attempt)
        juce::Thread::sleep(10);
    expect(!recoveryEngine.pluginRuntimeTransitionPending()
               && std::abs(
                      recoveryEngine.activeSnapshotSampleRateForTesting()
                      - 48000.0)
                      < 0.1,
           ("Failed plugin-inclusive rendering restores the live runtime"
            " (snapshot sample rate "
            + juce::String(
                recoveryEngine.activeSnapshotSampleRateForTesting(),
                1)
            + ").")
               .toRawUTF8());
    const auto unavailableCaptures =
        recoveryEngine.capturePluginStates(1000);
    expect(unavailableCaptures.empty()
               || (unavailableCaptures.front().result.failed()
                   && unavailableCaptures.front()
                          .preservePreviousState),
           "Unavailable runtimes preserve the last verified state without blocking project save.");

    studio::StudioAudioEngine reloadEngine;
    auto validProject = studio::Project::createDefault();
    expect(reloadEngine.updateProject(validProject).wasOk(),
           "A valid project is ready before a rejected runtime reload.");
    for (int attempt = 0;
         attempt < 100 && reloadEngine.pluginRuntimeTransitionPending();
         ++attempt)
        juce::Thread::sleep(10);

    auto invalidProject = validProject;
    studio::RoutingConnection invalidRoute;
    invalidRoute.kind = studio::RouteKind::send;
    invalidRoute.sourceTrackId = "missing-track";
    invalidRoute.destination.type = studio::RouteEndpointType::track;
    invalidRoute.destination.trackId = validProject.tracks.front().id;
    invalidProject.routingConnections.push_back(invalidRoute);
    expect(reloadEngine.forcePluginRuntimeReload(invalidProject, {}).failed(),
           "Invalid live projects reject explicit runtime reloads.");
    expect(!reloadEngine.pluginRuntimeTransitionPending(),
           "Rejected runtime reloads preserve the previous stable state.");
}
