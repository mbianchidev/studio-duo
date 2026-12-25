#include "ClapPluginInstance.h"

#include "logging/StudioLogger.h"
#include "PluginTransport.h"

#include <clap/clap.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <vector>

namespace studio
{
namespace
{
std::optional<std::int64_t> clapFixedTime(double value, double scale) noexcept
{
    const auto scaled = value * scale;
    if (!std::isfinite(scaled)
        || scaled >= static_cast<double>(std::numeric_limits<std::int64_t>::max())
        || scaled < static_cast<double>(std::numeric_limits<std::int64_t>::min()))
        return std::nullopt;
    return static_cast<std::int64_t>(std::llround(scaled));
}

std::optional<clap_event_transport_t> clapTransport(const juce::AudioPlayHead* playHead)
{
    if (playHead == nullptr)
        return std::nullopt;
    const auto position = playHead->getPosition();
    if (!position)
        return std::nullopt;
    clap_event_transport_t result {};
    const auto* native = dynamic_cast<const PluginHostPlayHead*>(playHead);
    const auto nativeState = native != nullptr ? native->transport() : std::nullopt;
    result.header = { static_cast<std::uint32_t>(sizeof(result)), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_TRANSPORT, 0 };
    if (const auto bpm = position->getBpm(); bpm && std::isfinite(*bpm) && *bpm > 0.0)
    {
        result.tempo = *bpm;
        result.flags |= CLAP_TRANSPORT_HAS_TEMPO;
        if (nativeState)
            result.tempo_inc = nativeState->bpmIncrementPerSample;
    }
    if (const auto ppq = position->getPpqPosition())
        if (const auto fixed = clapFixedTime(*ppq, CLAP_BEATTIME_FACTOR))
        {
            result.song_pos_beats = *fixed;
            result.flags |= CLAP_TRANSPORT_HAS_BEATS_TIMELINE;
        }
    if (const auto seconds = position->getTimeInSeconds())
        if (const auto fixed = clapFixedTime(*seconds, CLAP_SECTIME_FACTOR))
        {
            result.song_pos_seconds = *fixed;
            result.flags |= CLAP_TRANSPORT_HAS_SECONDS_TIMELINE;
        }
    if (const auto meter = position->getTimeSignature();
        meter && meter->numerator > 0 && meter->numerator <= UINT16_MAX
            && meter->denominator > 0 && meter->denominator <= UINT16_MAX)
    {
        result.tsig_num = static_cast<std::uint16_t>(meter->numerator);
        result.tsig_denom = static_cast<std::uint16_t>(meter->denominator);
        result.flags |= CLAP_TRANSPORT_HAS_TIME_SIGNATURE;
    }
    if (const auto bar = position->getPpqPositionOfLastBarStart())
        if (const auto fixed = clapFixedTime(*bar, CLAP_BEATTIME_FACTOR))
            result.bar_start = *fixed;
    if (const auto count = position->getBarCount())
        result.bar_number = static_cast<std::int32_t>(
            std::clamp<std::int64_t>(*count, INT32_MIN, INT32_MAX));
    if (const auto loops = position->getLoopPoints())
    {
        const auto start = clapFixedTime(loops->ppqStart, CLAP_BEATTIME_FACTOR);
        const auto end = clapFixedTime(loops->ppqEnd, CLAP_BEATTIME_FACTOR);
        if (start && end)
        {
            result.loop_start_beats = *start;
            result.loop_end_beats = *end;
            if (position->getIsLooping())
            {
                result.flags |= CLAP_TRANSPORT_IS_LOOP_ACTIVE;
                const auto secondsStart = nativeState
                    ? clapFixedTime(nativeState->loopStartSeconds, CLAP_SECTIME_FACTOR) : std::nullopt;
                const auto secondsEnd = nativeState
                    ? clapFixedTime(nativeState->loopEndSeconds, CLAP_SECTIME_FACTOR) : std::nullopt;
                if (secondsStart && secondsEnd && *secondsEnd > *secondsStart)
                {
                    result.loop_start_seconds = *secondsStart;
                    result.loop_end_seconds = *secondsEnd;
                }
                else
                    result.flags &= ~static_cast<std::uint32_t>(CLAP_TRANSPORT_HAS_SECONDS_TIMELINE);
            }
        }
    }
    if (position->getIsPlaying())
        result.flags |= CLAP_TRANSPORT_IS_PLAYING;
    if (position->getIsRecording())
        result.flags |= CLAP_TRANSPORT_IS_RECORDING;
    return result;
}

juce::String pluginFile(const juce::String& fileOrIdentifier)
{
    return fileOrIdentifier.upToFirstOccurrenceOf("|", false, false);
}

juce::String pluginId(const juce::String& fileOrIdentifier)
{
    return fileOrIdentifier.fromFirstOccurrenceOf("|", false, false);
}

juce::File executableFor(const juce::File& plugin)
{
#if JUCE_MAC
    if (plugin.isDirectory())
    {
        const auto executableDirectory = plugin.getChildFile("Contents")
                                             .getChildFile("MacOS");
        const auto expected = executableDirectory.getChildFile(
            plugin.getFileNameWithoutExtension());
        if (expected.existsAsFile())
            return expected;
        juce::Array<juce::File> executables;
        executableDirectory.findChildFiles(
            executables,
            juce::File::findFiles,
            false);
        if (!executables.isEmpty())
            return executables.getFirst();
    }
#endif
    return plugin;
}

juce::AudioChannelSet channelSet(std::uint32_t channels)
{
    if (channels == 1)
        return juce::AudioChannelSet::mono();
    if (channels == 2)
        return juce::AudioChannelSet::stereo();
    return juce::AudioChannelSet::discreteChannels(
        static_cast<int>(channels));
}

int boundedEventOffset(
    std::uint32_t offset,
    int upperBound) noexcept
{
    return static_cast<int>(std::min<std::uint64_t>(
        offset,
        static_cast<std::uint64_t>(
            std::max(0, upperBound))));
}

bool automationFitsCapacity(
    std::span<const PluginBridgeParameterEvent> events,
    int numSamples,
    std::size_t capacity) noexcept
{
    if (numSamples <= 0)
        return events.empty();

    const auto lastSample = numSamples - 1;
    std::uint64_t required = 0;
    for (const auto& event : events)
    {
        const auto start = boundedEventOffset(
            event.sampleOffset,
            lastSample);
        auto expanded = std::uint64_t { 1 };
        if ((event.flags
             & PluginBridgeParameterEvent::rampFlag)
                != 0
            && event.rampEndOffset > event.sampleOffset)
        {
            const auto end = boundedEventOffset(
                event.rampEndOffset,
                lastSample);
            expanded = end >= start
                ? static_cast<std::uint64_t>(
                      end - start + 1)
                : 0;
        }
        required += expanded;
        if (required > capacity)
            return false;
    }
    return true;
}
}

class ClapPluginInstance::Impl
{
public:
    static constexpr std::size_t maximumScheduledAutomationEvents =
        static_cast<std::size_t>(
            PluginBridgeSharedState::maxParameterEvents)
        * 4;

    struct Module
    {
        ~Module()
        {
            if (initialized && entry != nullptr)
                entry->deinit();
        }

        static std::shared_ptr<Module> open(const juce::File& bundle,
                                            juce::String& error)
        {
            auto module = std::make_shared<Module>();
            module->bundle = bundle;
            const auto executable = executableFor(bundle);
            if (!executable.existsAsFile()
                || !module->library.open(executable.getFullPathName()))
            {
                error = "Could not load the CLAP module.";
                return {};
            }
            module->entry =
                reinterpret_cast<const clap_plugin_entry_t*>(
                    module->library.getFunction("clap_entry"));
            if (module->entry == nullptr
                || !clap_version_is_compatible(
                    module->entry->clap_version))
            {
                error = "The CLAP module has no compatible entry point.";
                return {};
            }
            if (!module->entry->init(bundle.getFullPathName().toRawUTF8()))
            {
                error = "The CLAP module failed to initialize.";
                return {};
            }
            module->initialized = true;
            module->factory =
                static_cast<const clap_plugin_factory_t*>(
                    module->entry->get_factory(CLAP_PLUGIN_FACTORY_ID));
            if (module->factory == nullptr)
            {
                error = "The CLAP module has no plugin factory.";
                return {};
            }
            return module;
        }

        juce::File bundle;
        juce::DynamicLibrary library;
        const clap_plugin_entry_t* entry = nullptr;
        const clap_plugin_factory_t* factory = nullptr;
        bool initialized = false;
    };

    struct Host
    {
        explicit Host(Impl& implementation)
            : owner(&implementation)
        {
            value = {
                CLAP_VERSION,
                this,
                "Studio Duo",
                "Studio Duo",
                "https://github.com/synctune-music/studio-duo",
                STUDIO_DUO_VERSION,
                getExtension,
                requestRestart,
                requestProcess,
                requestCallback
            };
        }

        static const void* CLAP_ABI getExtension(
            const clap_host_t* host,
            const char* id)
        {
            if (id == nullptr)
                return nullptr;
            if (std::strcmp(id, CLAP_EXT_THREAD_CHECK) == 0)
                return &threadCheck;
            if (std::strcmp(id, CLAP_EXT_PARAMS) == 0)
                return &hostParams;
            if (std::strcmp(id, CLAP_EXT_LATENCY) == 0)
                return &hostLatency;
            if (std::strcmp(id, CLAP_EXT_AUDIO_PORTS) == 0)
                return &hostAudioPorts;
            if (std::strcmp(id, CLAP_EXT_STATE) == 0)
                return &hostState;
            juce::ignoreUnused(host);
            return nullptr;
        }

        static void CLAP_ABI requestRestart(const clap_host_t* host)
        {
            static_cast<Host*>(host->host_data)
                ->restartRequested.store(true, std::memory_order_release);
        }

        static void CLAP_ABI requestProcess(const clap_host_t* host)
        {
            static_cast<Host*>(host->host_data)
                ->processRequested.store(true, std::memory_order_release);
        }

        static void CLAP_ABI requestCallback(const clap_host_t* host)
        {
            static_cast<Host*>(host->host_data)
                ->callbackRequested.store(true, std::memory_order_release);
        }

        static bool CLAP_ABI isMainThread(const clap_host_t*)
        {
            const auto* messages =
                juce::MessageManager::getInstanceWithoutCreating();
            return messages != nullptr
                && messages->isThisTheMessageThread()
                && audioThreadDepth == 0;
        }

        static bool CLAP_ABI isAudioThread(const clap_host_t*)
        {
            return audioThreadDepth > 0;
        }

        static void CLAP_ABI rescanParams(const clap_host_t* host,
                                          clap_param_rescan_flags flags)
        {
            auto& owner = *static_cast<Host*>(host->host_data)->owner;
            owner.parameterRescanFlags.fetch_or(
                flags,
                std::memory_order_release);
        }

        static void CLAP_ABI clearParam(const clap_host_t* host,
                                        clap_id,
                                        clap_param_clear_flags)
        {
            static_cast<Host*>(host->host_data)
                ->owner->parameterRescanFlags.fetch_or(
                    CLAP_PARAM_RESCAN_VALUES,
                    std::memory_order_release);
        }

        static void CLAP_ABI requestFlush(const clap_host_t* host)
        {
            static_cast<Host*>(host->host_data)
                ->owner->flushRequested.store(
                    true,
                    std::memory_order_release);
        }

        static void CLAP_ABI latencyChanged(const clap_host_t* host)
        {
            static_cast<Host*>(host->host_data)
                ->owner->latencyRefreshRequested.store(
                    true,
                    std::memory_order_release);
        }

        static bool CLAP_ABI supportsAudioPortRescan(
            const clap_host_t*,
            std::uint32_t flags)
        {
            constexpr std::uint32_t supported =
                CLAP_AUDIO_PORTS_RESCAN_NAMES
                | CLAP_AUDIO_PORTS_RESCAN_FLAGS;
            return (flags & ~supported) == 0;
        }

        static void CLAP_ABI rescanAudioPorts(
            const clap_host_t* host,
            std::uint32_t flags)
        {
            static_cast<Host*>(host->host_data)
                ->owner->audioPortRescanFlags.fetch_or(
                    flags,
                    std::memory_order_release);
        }

        static void CLAP_ABI markStateDirty(const clap_host_t* host)
        {
            static_cast<Host*>(host->host_data)
                ->owner->stateDirty.store(true, std::memory_order_release);
        }

        struct AudioThreadScope
        {
            AudioThreadScope()
            {
                ++audioThreadDepth;
            }

            ~AudioThreadScope()
            {
                --audioThreadDepth;
            }
        };

        inline static thread_local int audioThreadDepth = 0;
        inline static const clap_host_thread_check_t threadCheck {
            isMainThread,
            isAudioThread
        };
        inline static const clap_host_params_t hostParams {
            rescanParams,
            clearParam,
            requestFlush
        };
        inline static const clap_host_latency_t hostLatency {
            latencyChanged
        };
        inline static const clap_host_audio_ports_t hostAudioPorts {
            supportsAudioPortRescan,
            rescanAudioPorts
        };
        inline static const clap_host_state_t hostState {
            markStateDirty
        };

        clap_host_t value {};
        Impl* owner = nullptr;
        std::atomic<bool> restartRequested { false };
        std::atomic<bool> processRequested { false };
        std::atomic<bool> callbackRequested { false };
    };

    struct Port
    {
        juce::String name;
        std::uint32_t channels = 0;
        clap_id id = CLAP_INVALID_ID;
        clap_id inPlacePair = CLAP_INVALID_ID;
    };

    class Parameter final : public juce::HostedAudioProcessorParameter
    {
    public:
        Parameter(const clap_param_info_t& value,
                  const clap_plugin_t* pluginToUse,
                  const clap_plugin_params_t* extension)
            : info(value),
              pluginInstance(pluginToUse),
              params(extension)
        {
            double initial = info.default_value;
            if (params != nullptr)
                params->get_value(pluginInstance, info.id, &initial);
            plainValue.store(initial, std::memory_order_relaxed);
        }

        float getValue() const override
        {
            const auto range = info.max_value - info.min_value;
            return range > 0.0
                ? static_cast<float>(
                      (plainValue.load(std::memory_order_relaxed)
                       - info.min_value)
                      / range)
                : 0.0f;
        }

        void setValue(float normalized) override
        {
            if (isRemoved())
                return;
            plainValue.store(
                info.min_value
                    + (info.max_value - info.min_value)
                        * juce::jlimit(0.0f, 1.0f, normalized),
                std::memory_order_relaxed);
            dirty.store(true, std::memory_order_release);
        }

        float getDefaultValue() const override
        {
            const auto range = info.max_value - info.min_value;
            return range > 0.0
                ? static_cast<float>(
                      (info.default_value - info.min_value) / range)
                : 0.0f;
        }

        juce::String getName(int maximumLength) const override
        {
            return juce::String::fromUTF8(info.name)
                .substring(0, maximumLength);
        }

        juce::String getLabel() const override
        {
            return {};
        }

        float getValueForText(const juce::String& text) const override
        {
            auto plain = info.default_value;
            if (params == nullptr
                || !params->text_to_value(
                    pluginInstance,
                    info.id,
                    text.toRawUTF8(),
                    &plain))
                plain = text.getDoubleValue();
            const auto range = info.max_value - info.min_value;
            return range > 0.0
                ? static_cast<float>((plain - info.min_value) / range)
                : 0.0f;
        }

        juce::String getText(float normalized,
                             int maximumLength) const override
        {
            const auto plain = info.min_value
                + (info.max_value - info.min_value)
                    * juce::jlimit(0.0f, 1.0f, normalized);
            std::array<char, CLAP_NAME_SIZE> text {};
            if (params != nullptr
                && params->value_to_text(pluginInstance,
                                         info.id,
                                         plain,
                                         text.data(),
                                         static_cast<std::uint32_t>(
                                             text.size())))
                return juce::String::fromUTF8(text.data())
                    .substring(0, maximumLength);
            return juce::String(plain, 3).substring(0, maximumLength);
        }

        bool isAutomatable() const override
        {
            return (info.flags & CLAP_PARAM_IS_AUTOMATABLE) != 0;
        }

        bool isDiscrete() const override
        {
            return (info.flags & CLAP_PARAM_IS_STEPPED) != 0;
        }

        int getNumSteps() const override
        {
            const auto count = info.max_value - info.min_value + 1.0;
            const auto maximum = juce::AudioProcessor::getDefaultNumParameterSteps();
            return isDiscrete() && std::isfinite(count) && count >= 2.0 && count < maximum
                ? std::max(2, static_cast<int>(count)) : maximum;
        }

        juce::String getParameterID() const override
        {
            return juce::String(static_cast<juce::int64>(info.id));
        }

        [[nodiscard]] double plain() const noexcept
        {
            return plainValue.load(std::memory_order_relaxed);
        }

        [[nodiscard]] double plainForNormalized(
            float normalized) const noexcept
        {
            return info.min_value
                + (info.max_value - info.min_value)
                    * juce::jlimit(0.0f, 1.0f, normalized);
        }

        bool refresh()
        {
            double value = info.default_value;
            auto changed = false;
            if (params != nullptr
                && params->get_value(pluginInstance, info.id, &value))
                changed = !juce::exactlyEqual(plainValue.exchange(value, std::memory_order_relaxed), value);
            dirty.store(false, std::memory_order_release);
            return changed;
        }

        [[nodiscard]] bool consumeDirty() noexcept
        {
            return dirty.exchange(false, std::memory_order_acq_rel);
        }

        [[nodiscard]] bool isDirty() const noexcept
        {
            return dirty.load(std::memory_order_acquire);
        }

        [[nodiscard]] bool requiresProcess() const noexcept
        {
            return (info.flags & CLAP_PARAM_REQUIRES_PROCESS) != 0;
        }

        void updateFromPlugin(double value) noexcept
        {
            plainValue.store(value, std::memory_order_relaxed);
            dirty.store(false, std::memory_order_release);
        }

        void updateInfo(const clap_param_info_t& value)
        {
            info = value;
            removed.store(false, std::memory_order_release);
            refresh();
        }

        void markRemoved()
        {
            info.cookie = nullptr;
            constexpr auto mutableFlags =
                static_cast<clap_param_info_flags>(
                    CLAP_PARAM_IS_AUTOMATABLE
                    | CLAP_PARAM_IS_MODULATABLE
                    | CLAP_PARAM_REQUIRES_PROCESS);
            info.flags &= ~mutableFlags;
            info.flags |=
                CLAP_PARAM_IS_READONLY | CLAP_PARAM_IS_HIDDEN;
            std::snprintf(
                info.name,
                sizeof(info.name),
                "Removed parameter");
            dirty.store(false, std::memory_order_release);
            removed.store(true, std::memory_order_release);
        }

        [[nodiscard]] bool isRemoved() const noexcept
        {
            return removed.load(std::memory_order_acquire);
        }

        clap_param_info_t info {};

    private:
        const clap_plugin_t* pluginInstance = nullptr;
        const clap_plugin_params_t* params = nullptr;
        std::atomic<double> plainValue { 0.0 };
        std::atomic<bool> dirty { false };
        std::atomic<bool> removed { false };
    };

    struct InputEvents
    {
        union Event
        {
            clap_event_header_t header;
            clap_event_param_value_t parameter;
            clap_event_midi_t midi;
            clap_event_midi_sysex_t sysex;
        };

        InputEvents()
        {
            interface = { this, size, get };
        }

        static std::uint32_t CLAP_ABI size(
            const clap_input_events_t* list)
        {
            return static_cast<InputEvents*>(list->ctx)->count;
        }

        static const clap_event_header_t* CLAP_ABI get(
            const clap_input_events_t* list,
            std::uint32_t index)
        {
            const auto* events = static_cast<InputEvents*>(list->ctx);
            return index < events->count
                ? &events->values[index].header
                : nullptr;
        }

        clap_input_events_t interface {};
        std::vector<Event> values;
        std::uint32_t count = 0;
    };

    struct OutputEvents
    {
        explicit OutputEvents(Impl& implementation)
            : owner(&implementation)
        {
            interface = { this, tryPush };
        }

        static bool CLAP_ABI tryPush(
            const clap_output_events_t* list,
            const clap_event_header_t* header)
        {
            if (list == nullptr
                || header == nullptr
                || header->space_id != CLAP_CORE_EVENT_SPACE_ID)
                return true;
            auto* events = static_cast<OutputEvents*>(list->ctx);
            if (header->type == CLAP_EVENT_PARAM_VALUE
                && header->size >= sizeof(clap_event_param_value_t))
            {
                const auto* event =
                    reinterpret_cast<const clap_event_param_value_t*>(
                        header);
                if (auto* parameter =
                        events->owner->parameterFor(event->param_id))
                    parameter->updateFromPlugin(event->value);
                return true;
            }
            if (events->midiOutput == nullptr)
                return true;
            if (header->type == CLAP_EVENT_MIDI
                && header->size >= sizeof(clap_event_midi_t))
            {
                const auto* event =
                    reinterpret_cast<const clap_event_midi_t*>(
                        header);
                const auto messageSize = juce::jlimit(
                    1,
                    3,
                    juce::MidiMessage::
                        getMessageLengthFromFirstByte(
                            event->data[0]));
                events->midiOutput->addEvent(
                    event->data,
                    messageSize,
                    static_cast<int>(header->time));
            }
            else if (header->type == CLAP_EVENT_MIDI_SYSEX
                     && header->size
                         >= sizeof(clap_event_midi_sysex_t))
            {
                const auto* event =
                    reinterpret_cast<
                        const clap_event_midi_sysex_t*>(
                        header);
                if (event->buffer != nullptr && event->size > 0)
                {
                    events->midiOutput->addEvent(
                        event->buffer,
                        static_cast<int>(event->size),
                        static_cast<int>(header->time));
                }
            }
            else if ((header->type == CLAP_EVENT_NOTE_ON
                      || header->type == CLAP_EVENT_NOTE_OFF)
                     && header->size >= sizeof(clap_event_note_t))
            {
                const auto* event =
                    reinterpret_cast<const clap_event_note_t*>(
                        header);
                const auto channel = juce::jlimit(
                    1,
                    16,
                    static_cast<int>(event->channel) + 1);
                const auto note = juce::jlimit(
                    0,
                    127,
                    static_cast<int>(event->key));
                const auto velocity = static_cast<float>(
                    juce::jlimit(0.0, 1.0, event->velocity));
                events->midiOutput->addEvent(
                    header->type == CLAP_EVENT_NOTE_ON
                        ? juce::MidiMessage::noteOn(
                              channel,
                              note,
                              velocity)
                        : juce::MidiMessage::noteOff(
                              channel,
                              note,
                              velocity),
                    static_cast<int>(header->time));
            }
            return true;
        }

        clap_output_events_t interface {};
        Impl* owner = nullptr;
        juce::MidiBuffer* midiOutput = nullptr;
    };

    Impl()
        : outputEvents(*this)
    {
        automationBoundaries.reserve(
            static_cast<std::size_t>(
                PluginBridgeSharedState::maxParameterEvents * 2)
            + static_cast<std::size_t>(
                PluginBridgeSharedState::maxBlockSize / 8 + 2));
    }

    static std::unique_ptr<Impl> create(
        const juce::PluginDescription& description,
        juce::String& error)
    {
        auto implementation = std::make_unique<Impl>();
        implementation->description = description;
        implementation->module = Module::open(
            juce::File(pluginFile(description.fileOrIdentifier)),
            error);
        if (implementation->module == nullptr)
            return {};
        implementation->host =
            std::make_unique<Host>(*implementation);
        const auto id = pluginId(description.fileOrIdentifier);
        if (id.isEmpty())
        {
            error = "The CLAP plugin identifier is missing.";
            return {};
        }
        implementation->plugin =
            implementation->module->factory->create_plugin(
                implementation->module->factory,
                &implementation->host->value,
                id.toRawUTF8());
        if (implementation->plugin == nullptr
            || !implementation->plugin->init(implementation->plugin))
        {
            error = "The CLAP plugin failed to initialize.";
            return {};
        }

        implementation->audioPorts =
            static_cast<const clap_plugin_audio_ports_t*>(
                implementation->plugin->get_extension(
                    implementation->plugin,
                    CLAP_EXT_AUDIO_PORTS));
        implementation->notePorts =
            static_cast<const clap_plugin_note_ports_t*>(
                implementation->plugin->get_extension(
                    implementation->plugin,
                    CLAP_EXT_NOTE_PORTS));
        implementation->params =
            static_cast<const clap_plugin_params_t*>(
                implementation->plugin->get_extension(
                    implementation->plugin,
                    CLAP_EXT_PARAMS));
        implementation->state =
            static_cast<const clap_plugin_state_t*>(
                implementation->plugin->get_extension(
                    implementation->plugin,
                    CLAP_EXT_STATE));
        implementation->latency =
            static_cast<const clap_plugin_latency_t*>(
                implementation->plugin->get_extension(
                    implementation->plugin,
                    CLAP_EXT_LATENCY));
        implementation->tail =
            static_cast<const clap_plugin_tail_t*>(
                implementation->plugin->get_extension(
                    implementation->plugin,
                    CLAP_EXT_TAIL));
        implementation->scanPorts(true, implementation->inputs);
        implementation->scanPorts(false, implementation->outputs);
        implementation->scanNotePorts();
        return implementation;
    }

    ~Impl()
    {
        if (plugin != nullptr)
            plugin->destroy(plugin);
    }

    void scanPorts(bool input, std::vector<Port>& destination)
    {
        destination.clear();
        if (audioPorts == nullptr)
            return;
        const auto count = audioPorts->count(plugin, input);
        for (std::uint32_t index = 0; index < count; ++index)
        {
            clap_audio_port_info_t info {};
            if (!audioPorts->get(plugin, index, input, &info))
                continue;
            destination.push_back({
                juce::String::fromUTF8(info.name),
                info.channel_count,
                info.id,
                info.in_place_pair
            });
        }
    }

    void scanNotePorts()
    {
        acceptsMidiInput = false;
        producesMidiOutput = false;
        if (notePorts == nullptr)
            return;
        const auto supportsMidi = [this](bool input)
        {
            const auto count = notePorts->count(plugin, input);
            for (std::uint32_t index = 0; index < count; ++index)
            {
                clap_note_port_info_t info {};
                if (notePorts->get(plugin, index, input, &info)
                    && (info.supported_dialects
                        & CLAP_NOTE_DIALECT_MIDI)
                        != 0)
                    return true;
            }
            return false;
        };
        acceptsMidiInput = supportsMidi(true);
        producesMidiOutput = supportsMidi(false);
    }

    [[nodiscard]] Parameter* parameterFor(clap_id id) const noexcept
    {
        const auto found = std::find_if(
            parameters.begin(),
            parameters.end(),
            [id](const auto* parameter)
            {
                return !parameter->isRemoved()
                    && parameter->info.id == id;
            });
        return found != parameters.end() ? *found : nullptr;
    }

    [[nodiscard]] bool hasDirtyParameters() const noexcept
    {
        return std::any_of(
            parameters.cbegin(),
            parameters.cend(),
            [](const auto* parameter)
            {
                return !parameter->isRemoved()
                    && parameter->isDirty();
            });
    }

    [[nodiscard]] bool hasDirtyProcessParameters() const noexcept
    {
        return std::any_of(
            parameters.cbegin(),
            parameters.cend(),
            [](const auto* parameter)
            {
                return !parameter->isRemoved()
                    && parameter->requiresProcess()
                    && parameter->isDirty();
            });
    }

    void buildDirtyParameterEvents(bool processDelivery)
    {
        inputEvents.count = 0;
        for (auto* parameter : parameters)
        {
            if (parameter->isRemoved())
                continue;
            if (!processDelivery && parameter->requiresProcess())
                continue;
            if (!parameter->consumeDirty())
                continue;
            if (inputEvents.count >= inputEvents.values.size())
                break;
            auto& storage =
                inputEvents.values[inputEvents.count++];
            storage.parameter = {};
            auto& event = storage.parameter;
            event.header.size = sizeof(event);
            event.header.time = 0;
            event.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            event.header.type = CLAP_EVENT_PARAM_VALUE;
            event.param_id = parameter->info.id;
            event.cookie = parameter->info.cookie;
            event.note_id = -1;
            event.port_index = -1;
            event.channel = -1;
            event.key = -1;
            event.value = parameter->plain();
        }
    }

    bool beginProcessCall(bool mayWait) noexcept
    {
        const auto deadline = mayWait ? juce::Time::getMillisecondCounterHiRes() + 5000.0 : 0.0;
        for (;;)
        {
            if (!lifecycleChanging.load(std::memory_order_seq_cst) || lifecycleAdmissionOwner == this)
            {
                processCallsInFlight.fetch_add(1, std::memory_order_seq_cst);
                if (!lifecycleChanging.load(std::memory_order_seq_cst) || lifecycleAdmissionOwner == this)
                    return true;
                processCallsInFlight.fetch_sub(1, std::memory_order_seq_cst);
            }
            if (!mayWait || juce::Time::getMillisecondCounterHiRes() >= deadline)
                return false;
            juce::Thread::sleep(1);
        }
    }

    void waitForAudioCalls() const noexcept
    {
        while (processCallsInFlight.load(std::memory_order_seq_cst) > 0)
            juce::Thread::sleep(1);
    }

    void stopProcessingOnAudioThread() noexcept
    {
        if (!processing)
            return;
        Host::AudioThreadScope audioThread;
        plugin->stop_processing(plugin);
        processing = false;
    }

    void flushParameters(bool force)
    {
        if (params == nullptr)
            return;
        const auto recentlyProcessed =
            juce::Time::getMillisecondCounterHiRes()
                - lastProcessTimeMilliseconds.load(
                    std::memory_order_acquire)
            < 100.0;
        if (!force
            && active.load(std::memory_order_acquire)
            && processing.load(std::memory_order_acquire)
            && recentlyProcessed)
            return;

        lifecycleChanging.store(true, std::memory_order_seq_cst);
        waitForAudioCalls();
        const auto wasProcessing =
            processing.load(std::memory_order_acquire);
        if (wasProcessing)
            stopProcessingOnAudioThread();
        buildDirtyParameterEvents(false);
        const auto explicitlyRequested =
            flushRequested.exchange(false, std::memory_order_acq_rel);
        if (inputEvents.count == 0 && !explicitlyRequested)
        {
            lifecycleChanging.store(false, std::memory_order_seq_cst);
            return;
        }
        std::optional<Host::AudioThreadScope> audioThread;
        if (active.load(std::memory_order_acquire))
            audioThread.emplace();
        params->flush(
            plugin,
            &inputEvents.interface,
            &outputEvents.interface);
        if (wasProcessing)
            host->processRequested.store(
                true,
                std::memory_order_release);
        lifecycleChanging.store(false, std::memory_order_seq_cst);
    }

    bool refreshParameters(bool preservePendingChanges = false)
    {
        auto changed = false;
        for (auto* parameter : parameters)
            if (!preservePendingChanges || !parameter->isDirty())
                changed = parameter->refresh() || changed;
        return changed;
    }

    void prepareAudioBuffers()
    {
        inputBuffers.resize(inputs.size());
        outputBuffers.resize(outputs.size());
        inputPointers.resize(inputs.size());
        outputPointers.resize(outputs.size());
        for (std::size_t index = 0; index < inputs.size(); ++index)
            inputPointers[index].resize(inputs[index].channels);
        for (std::size_t index = 0; index < outputs.size(); ++index)
            outputPointers[index].resize(outputs[index].channels);
    }

    void processAutomationFallback(
        ClapPluginInstance& owner,
        juce::AudioBuffer<float>& audio,
        juce::MidiBuffer& midi,
        std::span<const PluginBridgeParameterEvent> events) noexcept
    {
        const auto samples = audio.getNumSamples();
        automationBoundaries.clear();
        automationBoundaries.push_back(0);
        automationBoundaries.push_back(samples);
        auto automationStride = samples;
        for (const auto& event : events)
        {
            const auto start = boundedEventOffset(
                event.sampleOffset,
                samples);
            automationBoundaries.push_back(start);
            if ((event.flags
                 & PluginBridgeParameterEvent::rampFlag)
                == 0)
                continue;

            const auto end = boundedEventOffset(
                event.rampEndOffset,
                samples);
            automationBoundaries.push_back(end);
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
        if (automationStride < samples)
        {
            for (auto offset = automationStride;
                 offset < samples;
                 offset += automationStride)
                automationBoundaries.push_back(offset);
        }
        std::sort(
            automationBoundaries.begin(),
            automationBoundaries.end());
        automationBoundaries.erase(
            std::unique(
                automationBoundaries.begin(),
                automationBoundaries.end()),
            automationBoundaries.end());

        for (std::size_t boundary = 0;
             boundary + 1 < automationBoundaries.size();
             ++boundary)
        {
            const auto offset = automationBoundaries[boundary];
            const auto next = automationBoundaries[boundary + 1];
            for (const auto& event : events)
            {
                if (event.parameterIndex
                        >= static_cast<std::uint32_t>(
                            parameters.size())
                    || parameters[
                           static_cast<std::size_t>(
                               event.parameterIndex)]->isRemoved())
                    continue;

                const auto start = boundedEventOffset(
                    event.sampleOffset,
                    samples);
                const auto end = boundedEventOffset(
                    event.rampEndOffset,
                    samples);
                auto* parameter = parameters[
                    static_cast<std::size_t>(
                        event.parameterIndex)];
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
                    parameter->setValue(
                        event.value
                        + (event.rampEndValue - event.value)
                            * progress);
                }
                else if (offset == start)
                {
                    parameter->setValue(event.value);
                }
            }

            if (next <= offset)
                continue;
            juce::AudioBuffer<float> segment(
                audio.getArrayOfWritePointers(),
                audio.getNumChannels(),
                offset,
                next - offset);
            owner.processBlock(segment, midi);
        }
    }

    void rebuildParameterMetadata(
        ClapPluginInstance& owner,
        bool rebuildAll)
    {
        if (params == nullptr)
            return;

        lifecycleChanging.store(true, std::memory_order_seq_cst);
        waitForAudioCalls();
        const auto wasActive = active.load(std::memory_order_acquire);
        if (rebuildAll)
        {
            stopProcessingOnAudioThread();
            if (active.exchange(false, std::memory_order_acq_rel))
                plugin->deactivate(plugin);
        }

        std::vector<Parameter*> hosted;
        for (auto* parameter : owner.getParameters())
            if (auto* clapParameter =
                    dynamic_cast<Parameter*>(parameter))
                hosted.push_back(clapParameter);

        const auto count = params->count(plugin);
        std::vector<clap_id> seenIds;
        seenIds.reserve(count);
        for (std::uint32_t index = 0; index < count; ++index)
        {
            clap_param_info_t info {};
            if (!params->get_info(plugin, index, &info))
                continue;
            if (std::find(
                    seenIds.begin(),
                    seenIds.end(),
                    info.id) != seenIds.end())
                continue;
            seenIds.push_back(info.id);

            const auto existing = std::find_if(
                hosted.begin(),
                hosted.end(),
                [&info](const auto* parameter)
                {
                    return parameter->info.id == info.id;
                });
            if (existing != hosted.end())
            {
                (*existing)->updateInfo(info);
            }
            else
            {
                auto parameter = std::make_unique<Parameter>(
                    info,
                    plugin,
                    params);
                auto* added = dynamic_cast<Parameter*>(
                    owner.addClapHostedParameter(
                        std::move(parameter)));
                if (added != nullptr)
                    hosted.push_back(added);
            }
        }
        for (auto* parameter : hosted)
        {
            if (std::find(
                    seenIds.begin(),
                    seenIds.end(),
                    parameter->info.id) == seenIds.end())
                parameter->markRemoved();
        }
        parameters = std::move(hosted);
        inputEvents.values.resize(
            parameters.size()
            + maximumScheduledAutomationEvents
            + PluginBridgeSharedState::maxMidiEvents);
        scheduledAutomationEventCount = 0;

        if (rebuildAll && wasActive)
        {
            if (plugin->activate(
                    plugin,
                    sampleRate,
                    1,
                    static_cast<std::uint32_t>(
                        maximumBlockSize)))
            {
                active.store(true, std::memory_order_release);
                host->processRequested.store(
                    true,
                    std::memory_order_release);
                refreshLatency(owner);
                refreshParameters(true);
            }
        }
        lifecycleChanging.store(false, std::memory_order_seq_cst);
        owner.updateHostDisplay(
            juce::AudioProcessor::ChangeDetails {}
                .withParameterInfoChanged(true)
                .withLatencyChanged(rebuildAll));
    }

    void refreshLatency(ClapPluginInstance& owner)
    {
        if (latency != nullptr)
        {
            owner.setLatencySamples(static_cast<int>(
                latency->get(plugin)));
        }
    }

    void drainMainThread(ClapPluginInstance& owner)
    {
        auto parameterValuesChanged = false;
        if (host->callbackRequested.exchange(
                false,
                std::memory_order_acq_rel)
            && plugin->on_main_thread != nullptr)
        {
            plugin->on_main_thread(plugin);
            parameterValuesChanged = refreshParameters();
        }

        const auto restart = host->restartRequested.exchange(
            false,
            std::memory_order_acq_rel);
        const auto portFlags = audioPortRescanFlags.exchange(
            0,
            std::memory_order_acq_rel);
        if (restart)
        {
            owner.prepareToPlay(sampleRate, maximumBlockSize);
            refreshParameters();
            owner.updateHostDisplay();
        }
        else if (portFlags != 0)
        {
            owner.updateHostDisplay();
        }
        else if (latencyRefreshRequested.exchange(
                     false,
                     std::memory_order_acq_rel))
        {
            refreshLatency(owner);
            owner.updateHostDisplay();
        }

        if (host->processRequested.exchange(
                false,
                std::memory_order_acq_rel)
            && active.load(std::memory_order_acquire))
        {
            lifecycleChanging.store(true, std::memory_order_seq_cst);
            waitForAudioCalls();
            if (active.load(std::memory_order_acquire)
                && !processing.load(std::memory_order_acquire))
            {
                Host::AudioThreadScope audioThread;
                processing.store(
                    plugin->start_processing(plugin),
                    std::memory_order_release);
            }
            lifecycleChanging.store(false, std::memory_order_seq_cst);
        }

        const auto rescanFlags = parameterRescanFlags.exchange(
            0,
            std::memory_order_acq_rel);
        if ((rescanFlags & CLAP_PARAM_RESCAN_ALL) != 0)
            rebuildParameterMetadata(owner, true);
        else if ((rescanFlags & CLAP_PARAM_RESCAN_INFO) != 0)
            rebuildParameterMetadata(owner, false);
        else if ((rescanFlags & CLAP_PARAM_RESCAN_VALUES) != 0)
            parameterValuesChanged = refreshParameters() || parameterValuesChanged;
        if ((rescanFlags & CLAP_PARAM_RESCAN_TEXT) != 0 || parameterValuesChanged)
        {
            owner.updateHostDisplay(
                juce::AudioProcessor::ChangeDetails {}
                    .withParameterInfoChanged(true));
        }

        if (flushRequested.load(std::memory_order_acquire)
            || hasDirtyParameters())
        {
            flushParameters(false);
        }
    }

    juce::Result validateSavedState(
        const juce::MemoryBlock& candidate)
    {
        auto validationHost = std::make_unique<Host>(*this);
        const auto id = pluginId(description.fileOrIdentifier);
        const auto* validationPlugin =
            module->factory->create_plugin(
                module->factory,
                &validationHost->value,
                id.toRawUTF8());
        if (validationPlugin == nullptr
            || validationPlugin == plugin)
            return juce::Result::fail(
                "The CLAP plugin could not create a disposable state-validation instance.");

        struct PluginGuard
        {
            ~PluginGuard()
            {
                if (value != nullptr)
                    value->destroy(value);
            }
            const clap_plugin_t* value = nullptr;
        } pluginGuard { validationPlugin };
        if (!validationPlugin->init(validationPlugin))
            return juce::Result::fail(
                "The CLAP state-validation instance failed to initialize.");

        const auto* validationState =
            static_cast<const clap_plugin_state_t*>(
                validationPlugin->get_extension(
                    validationPlugin,
                    CLAP_EXT_STATE));
        if (validationState == nullptr)
            return juce::Result::fail(
                "The disposable CLAP instance does not expose state loading.");

        juce::MemoryInputStream input(candidate, false);
        clap_istream_t stream {
            &input,
            [](const clap_istream_t* value,
               void* destination,
               std::uint64_t bytes) -> std::int64_t
            {
                auto* source =
                    static_cast<juce::MemoryInputStream*>(
                        value->ctx);
                const auto requested = static_cast<int>(
                    std::min<std::uint64_t>(
                        bytes,
                        static_cast<std::uint64_t>(INT_MAX)));
                return static_cast<std::int64_t>(
                    source->read(destination, requested));
            }
        };
        return validationState->load(
                   validationPlugin,
                   &stream)
            ? juce::Result::ok()
            : juce::Result::fail(
                  "The CLAP plugin rejected its saved state in a disposable validation instance.");
    }

    std::shared_ptr<Module> module;
    std::unique_ptr<Host> host;
    const clap_plugin_t* plugin = nullptr;
    const clap_plugin_audio_ports_t* audioPorts = nullptr;
    const clap_plugin_note_ports_t* notePorts = nullptr;
    const clap_plugin_params_t* params = nullptr;
    const clap_plugin_state_t* state = nullptr;
    const clap_plugin_latency_t* latency = nullptr;
    const clap_plugin_tail_t* tail = nullptr;
    juce::PluginDescription description;
    std::vector<Port> inputs;
    std::vector<Port> outputs;
    std::vector<Parameter*> parameters;
    juce::AudioBuffer<float> inputScratch;
    std::vector<clap_audio_buffer_t> inputBuffers;
    std::vector<clap_audio_buffer_t> outputBuffers;
    std::vector<std::vector<float*>> inputPointers;
    std::vector<std::vector<float*>> outputPointers;
    InputEvents inputEvents;
    std::vector<clap_event_param_value_t> scheduledAutomationEvents;
    std::vector<int> automationBoundaries;
    std::uint32_t scheduledAutomationEventCount = 0;
    std::atomic<std::uint64_t> scheduledAutomationEventsDropped { 0 };
    OutputEvents outputEvents;
    std::array<std::uint8_t,
               PluginBridgeSharedState::maxMidiBytes> midiInputData {};
    std::size_t midiInputBytes = 0;
    bool acceptsMidiInput = false;
    bool producesMidiOutput = false;
    std::atomic<bool> active { false };
    std::atomic<bool> processing { false };
    double sampleRate = 48000.0;
    int maximumBlockSize = 512;
    std::int64_t steadyTime = 0;
    std::atomic<bool> lifecycleChanging { false };
    std::atomic<int> processCallsInFlight { 0 };
    std::atomic<std::uint64_t> suppressedProcessBlocks { 0 };
    std::atomic<bool> isolatedWorkerProcessing { false };
    std::atomic<bool> resetRequested { false };
    enum class PreparationFailure { none, requiresRealtime, renderingMode, activation, mainThread };
    std::atomic<PreparationFailure> preparationFailure { PreparationFailure::none };
    inline static thread_local const Impl* lifecycleAdmissionOwner = nullptr;
    std::atomic<bool> flushRequested { false };
    std::atomic<std::uint32_t> parameterRescanFlags { 0 };
    std::atomic<std::uint32_t> audioPortRescanFlags { 0 };
    std::atomic<bool> latencyRefreshRequested { false };
    std::atomic<bool> stateDirty { false };
    std::atomic<double> lastProcessTimeMilliseconds { 0.0 };
};

juce::AudioProcessor::BusesProperties ClapPluginInstance::busesFor(
    const Impl& impl)
{
    BusesProperties buses;
    for (const auto& input : impl.inputs)
        buses.addBus(true, input.name, channelSet(input.channels), true);
    for (const auto& output : impl.outputs)
        buses.addBus(false, output.name, channelSet(output.channels), true);
    return buses;
}

std::unique_ptr<ClapPluginInstance> ClapPluginInstance::create(
    const juce::PluginDescription& description,
    double sampleRate,
    int blockSize,
    juce::String& error)
{
    const auto* messages =
        juce::MessageManager::getInstanceWithoutCreating();
    if (messages != nullptr && !messages->isThisTheMessageThread())
    {
        auto created = juce::MessageManager::callSync(
            [&description, sampleRate, blockSize, &error]
            {
                return ClapPluginInstance::create(
                    description,
                    sampleRate,
                    blockSize,
                    error);
            });
        if (created.has_value())
            return std::move(*created);
        error = "The CLAP main thread is unavailable.";
        return {};
    }
    if (messages == nullptr)
    {
        error = "CLAP hosting requires an initialized message thread.";
        return {};
    }

    auto implementation = Impl::create(description, error);
    if (implementation == nullptr)
        return {};
    const auto buses = busesFor(*implementation);
    auto instance = std::unique_ptr<ClapPluginInstance>(
        new ClapPluginInstance(
            std::move(implementation),
            buses));
    instance->setRateAndBufferSizeDetails(sampleRate, blockSize);
    return instance;
}

ClapPluginInstance::ClapPluginInstance(
    std::unique_ptr<Impl> implementation,
    const BusesProperties& buses)
    : juce::AudioPluginInstance(buses),
      impl(std::move(implementation))
{
    impl->prepareAudioBuffers();
    if (impl->params == nullptr)
    {
        startTimerHz(50);
        return;
    }
    const auto count = impl->params->count(impl->plugin);
    for (std::uint32_t index = 0; index < count; ++index)
    {
        clap_param_info_t info {};
        if (!impl->params->get_info(impl->plugin, index, &info))
            continue;
        auto parameter = std::make_unique<Impl::Parameter>(
            info,
            impl->plugin,
            impl->params);
        impl->parameters.push_back(parameter.get());
        addClapHostedParameter(std::move(parameter));
    }
    impl->scheduledAutomationEvents.resize(
        Impl::maximumScheduledAutomationEvents);
    impl->inputEvents.values.resize(
        impl->parameters.size()
        + Impl::maximumScheduledAutomationEvents
        + PluginBridgeSharedState::maxMidiEvents);
    startTimerHz(50);
}

juce::AudioProcessorParameter*
ClapPluginInstance::addClapHostedParameter(
    std::unique_ptr<juce::HostedAudioProcessorParameter> parameter)
{
    auto* result = parameter.get();
    addHostedParameter(std::move(parameter));
    return result;
}

ClapPluginInstance::~ClapPluginInstance()
{
    stopTimer();
    releaseResources();
    auto* implementation = impl.release();
    if (implementation == nullptr)
        return;
    const auto* messages =
        juce::MessageManager::getInstanceWithoutCreating();
    if (messages == nullptr || messages->isThisTheMessageThread())
    {
        delete implementation;
        return;
    }
    if (!juce::MessageManager::callSync(
            [implementation]
            {
                delete implementation;
            }))
    {
        logError(
            "clap.lifecycle",
            "Destruction main thread unavailable.");
    }
}

const juce::String ClapPluginInstance::getName() const
{
    return impl->description.name;
}

void ClapPluginInstance::prepareToPlay(double sampleRate, int maximumBlockSize)
{
    const auto activate = [this,
                           sampleRate,
                           blockSize = std::max(1, maximumBlockSize)]
    {
        using Failure = Impl::PreparationFailure;
        auto parameterValuesChanged = false;
        impl->lifecycleChanging.store(true, std::memory_order_seq_cst);
        impl->waitForAudioCalls();
        impl->stopProcessingOnAudioThread();
        if (impl->active.exchange(false, std::memory_order_acq_rel))
            impl->plugin->deactivate(impl->plugin);
        impl->preparationFailure.store(Failure::none, std::memory_order_release);
        const auto* rendering = static_cast<const clap_plugin_render_t*>(
            impl->plugin->get_extension(impl->plugin, CLAP_EXT_RENDER));
        if (rendering != nullptr)
        {
            const auto hardRealtime = rendering->has_hard_realtime_requirement != nullptr
                && rendering->has_hard_realtime_requirement(impl->plugin);
            if (isNonRealtime() && hardRealtime)
                impl->preparationFailure.store(Failure::requiresRealtime, std::memory_order_release);
            else if (rendering->set == nullptr
                || !rendering->set(impl->plugin, isNonRealtime() ? CLAP_RENDER_OFFLINE : CLAP_RENDER_REALTIME))
                impl->preparationFailure.store(Failure::renderingMode, std::memory_order_release);
            if (impl->preparationFailure.load(std::memory_order_acquire) != Failure::none)
            {
                impl->lifecycleChanging.store(false, std::memory_order_seq_cst);
                logError("clap.lifecycle", preparationResult().getErrorMessage());
                return;
            }
        }
        impl->sampleRate = sampleRate;
        impl->maximumBlockSize = blockSize;
        impl->inputScratch.setSize(
            std::max(1, getTotalNumInputChannels()),
            impl->maximumBlockSize,
            false,
            true,
            false);
        impl->inputScratch.clear();
        impl->steadyTime = 0;
        if (impl->plugin->activate(
                impl->plugin,
                impl->sampleRate,
                1,
                static_cast<std::uint32_t>(
                    impl->maximumBlockSize)))
        {
            impl->active.store(true, std::memory_order_release);
            impl->host->processRequested.store(
                true,
                std::memory_order_release);
            impl->refreshLatency(*this);
            parameterValuesChanged = impl->refreshParameters(true);
        }
        else
        {
            impl->preparationFailure.store(Failure::activation, std::memory_order_release);
            logError("clap.lifecycle", "The CLAP processor rejected audio activation.");
        }
        impl->lifecycleChanging.store(false, std::memory_order_seq_cst);
        if (parameterValuesChanged)
            updateHostDisplay(juce::AudioProcessor::ChangeDetails {}.withParameterInfoChanged(true));
    };
    const auto* messages =
        juce::MessageManager::getInstanceWithoutCreating();
    if (messages != nullptr && messages->isThisTheMessageThread())
        activate();
    else if (!juce::MessageManager::callSync(
                  [activate]
                  {
                      activate();
                  }))
    {
        impl->preparationFailure.store(Impl::PreparationFailure::mainThread, std::memory_order_release);
        logError("clap.lifecycle", "Activation main thread unavailable.");
    }
}

void ClapPluginInstance::releaseResources()
{
    if (impl == nullptr || impl->plugin == nullptr)
        return;
    const auto deactivate = [this]
    {
        impl->lifecycleChanging.store(true, std::memory_order_seq_cst);
        impl->waitForAudioCalls();
        impl->stopProcessingOnAudioThread();
        if (impl->active.exchange(false, std::memory_order_acq_rel))
            impl->plugin->deactivate(impl->plugin);
        impl->lifecycleChanging.store(false, std::memory_order_seq_cst);
    };
    const auto* messages =
        juce::MessageManager::getInstanceWithoutCreating();
    if (messages == nullptr || messages->isThisTheMessageThread())
        deactivate();
    else if (!juce::MessageManager::callSync(
                  [deactivate]
                  {
                      deactivate();
                  }))
        logError(
            "clap.lifecycle",
            "Deactivation main thread unavailable.");
}

void ClapPluginInstance::reset()
{
    impl->resetRequested.store(true, std::memory_order_release);
}

void ClapPluginInstance::processBlock(juce::AudioBuffer<float>& audio,
                                      juce::MidiBuffer& midi)
{
    juce::ScopedNoDenormals noDenormals;
    if (!impl->beginProcessCall(isNonRealtime() || impl->isolatedWorkerProcessing.load(std::memory_order_relaxed)))
    {
        impl->suppressedProcessBlocks.fetch_add(1, std::memory_order_relaxed);
        audio.clear();
        return;
    }
    struct ProcessScope
    {
        ~ProcessScope()
        {
            count.fetch_sub(1, std::memory_order_seq_cst);
        }
        std::atomic<int>& count;
    } processScope { impl->processCallsInFlight };
    if (!impl->active.load(std::memory_order_acquire))
    {
        impl->suppressedProcessBlocks.fetch_add(1, std::memory_order_relaxed);
        audio.clear();
        return;
    }
    if (audio.getNumChannels() < std::max(getTotalNumInputChannels(), getTotalNumOutputChannels()))
    {
        impl->suppressedProcessBlocks.fetch_add(1, std::memory_order_relaxed);
        audio.clear();
        return;
    }

    Impl::Host::AudioThreadScope audioThread;
    impl->lastProcessTimeMilliseconds.store(
        juce::Time::getMillisecondCounterHiRes(),
        std::memory_order_release);
    if (!impl->processing.load(std::memory_order_acquire))
    {
        impl->host->processRequested.store(
            false,
            std::memory_order_release);
        if (!impl->plugin->start_processing(impl->plugin))
        {
            impl->suppressedProcessBlocks.fetch_add(1, std::memory_order_relaxed);
            audio.clear();
            return;
        }
        impl->processing.store(true, std::memory_order_release);
    }
    if (impl->resetRequested.exchange(false, std::memory_order_acq_rel))
        impl->plugin->reset(impl->plugin);
    impl->buildDirtyParameterEvents(true);
    for (std::uint32_t index = 0;
         index < impl->scheduledAutomationEventCount
         && impl->inputEvents.count < impl->inputEvents.values.size();
         ++index)
    {
        if (impl->scheduledAutomationEvents[index].header.time
            < static_cast<std::uint32_t>(audio.getNumSamples()))
        {
            impl->inputEvents.values[
                impl->inputEvents.count++].parameter =
                    impl->scheduledAutomationEvents[index];
        }
    }
    impl->scheduledAutomationEventCount = 0;
    impl->midiInputBytes = 0;
    if (impl->acceptsMidiInput)
    {
        for (const auto metadata : midi)
        {
            if (impl->inputEvents.count
                >= impl->inputEvents.values.size())
                break;
            const auto bytes = metadata.numBytes;
            if (metadata.data == nullptr || bytes <= 0)
                continue;
            auto& storage = impl->inputEvents.values[
                impl->inputEvents.count];
            if (bytes <= 3)
            {
                storage.midi = {};
                storage.midi.header.size =
                    sizeof(storage.midi);
                storage.midi.header.time =
                    static_cast<std::uint32_t>(
                        juce::jlimit(
                            0,
                            std::max(
                                0,
                                audio.getNumSamples() - 1),
                            metadata.samplePosition));
                storage.midi.header.space_id =
                    CLAP_CORE_EVENT_SPACE_ID;
                storage.midi.header.type =
                    CLAP_EVENT_MIDI;
                storage.midi.port_index = 0;
                std::copy_n(
                    metadata.data,
                    bytes,
                    storage.midi.data);
                ++impl->inputEvents.count;
                continue;
            }
            const auto byteCount =
                static_cast<std::size_t>(bytes);
            if (byteCount > impl->midiInputData.size()
                || impl->midiInputBytes
                    > impl->midiInputData.size() - byteCount)
                continue;
            std::copy_n(
                metadata.data,
                bytes,
                impl->midiInputData.begin()
                    + static_cast<std::ptrdiff_t>(
                        impl->midiInputBytes));
            storage.sysex = {};
            storage.sysex.header.size =
                sizeof(storage.sysex);
            storage.sysex.header.time =
                static_cast<std::uint32_t>(
                    juce::jlimit(
                        0,
                        std::max(
                            0,
                            audio.getNumSamples() - 1),
                        metadata.samplePosition));
            storage.sysex.header.space_id =
                CLAP_CORE_EVENT_SPACE_ID;
            storage.sysex.header.type =
                CLAP_EVENT_MIDI_SYSEX;
            storage.sysex.port_index = 0;
            storage.sysex.buffer =
                impl->midiInputData.data()
                + impl->midiInputBytes;
            storage.sysex.size =
                static_cast<std::uint32_t>(bytes);
            impl->midiInputBytes += byteCount;
            ++impl->inputEvents.count;
        }
        midi.clear();
    }
    std::sort(
        impl->inputEvents.values.begin(),
        impl->inputEvents.values.begin() + impl->inputEvents.count,
        [](const auto& left, const auto& right)
        {
            if (left.header.time != right.header.time)
                return left.header.time < right.header.time;
            if (left.header.type != right.header.type)
                return left.header.type < right.header.type;
            if (left.header.type == CLAP_EVENT_PARAM_VALUE)
            {
                return left.parameter.param_id
                    < right.parameter.param_id;
            }
            return false;
        });

    const auto inputCount = impl->inputs.size();
    const auto outputCount = impl->outputs.size();

    auto scratchChannel = 0;
    for (std::size_t bus = 0; bus < inputCount; ++bus)
    {
        const auto channels = std::min(
            getChannelCountOfBus(true, static_cast<int>(bus)),
            static_cast<int>(impl->inputPointers[bus].size()));
        const auto inputId = impl->inputs[bus].id;
        const auto inPlacePair = impl->inputs[bus].inPlacePair;
        const auto pairedOutput = inPlacePair
                != CLAP_INVALID_ID
            ? std::find_if(
                  impl->outputs.cbegin(),
                  impl->outputs.cend(),
                  [inputId, inPlacePair](const auto& output)
                  {
                      return output.id == inPlacePair
                          && output.inPlacePair == inputId;
                  })
            : impl->outputs.cend();
        const auto canProcessInPlace =
            pairedOutput != impl->outputs.cend();
        for (int channel = 0; channel < channels; ++channel)
        {
            const auto bufferChannel = getChannelIndexInProcessBlockBuffer(
                true,
                static_cast<int>(bus),
                channel);
            if (canProcessInPlace)
            {
                impl->inputPointers[bus][static_cast<std::size_t>(channel)] =
                    audio.getWritePointer(bufferChannel);
            }
            else
            {
                impl->inputScratch.copyFrom(
                    scratchChannel + channel,
                    0,
                    audio,
                    bufferChannel,
                    0,
                    audio.getNumSamples());
                impl->inputPointers[bus][static_cast<std::size_t>(channel)] =
                    impl->inputScratch.getWritePointer(
                        scratchChannel + channel);
            }
        }
        scratchChannel += channels;
        impl->inputBuffers[bus] = {
            impl->inputPointers[bus].data(),
            nullptr,
            static_cast<std::uint32_t>(channels),
            0,
            0
        };
    }
    for (std::size_t bus = 0; bus < outputCount; ++bus)
    {
        const auto channels = std::min(
            getChannelCountOfBus(false, static_cast<int>(bus)),
            static_cast<int>(impl->outputPointers[bus].size()));
        for (int channel = 0; channel < channels; ++channel)
        {
            const auto bufferChannel = getChannelIndexInProcessBlockBuffer(
                false,
                static_cast<int>(bus),
                channel);
            impl->outputPointers[bus][static_cast<std::size_t>(channel)] =
                audio.getWritePointer(bufferChannel);
        }
        impl->outputBuffers[bus] = {
            impl->outputPointers[bus].data(),
            nullptr,
            static_cast<std::uint32_t>(channels),
            0,
            0
        };
    }

    const auto transport = clapTransport(getPlayHead());
    clap_process_t process {
        impl->steadyTime,
        static_cast<std::uint32_t>(audio.getNumSamples()),
        transport ? &*transport : nullptr,
        impl->inputBuffers.data(),
        impl->outputBuffers.data(),
        static_cast<std::uint32_t>(inputCount),
        static_cast<std::uint32_t>(outputCount),
        &impl->inputEvents.interface,
        &impl->outputEvents.interface
    };
    impl->outputEvents.midiOutput =
        impl->producesMidiOutput ? &midi : nullptr;
    const auto status = impl->plugin->process(impl->plugin, &process);
    impl->outputEvents.midiOutput = nullptr;
    impl->steadyTime += audio.getNumSamples();
    if (status == CLAP_PROCESS_ERROR)
    {
        impl->suppressedProcessBlocks.fetch_add(1, std::memory_order_relaxed);
        audio.clear();
    }
    else if (status == CLAP_PROCESS_SLEEP)
    {
        impl->plugin->stop_processing(impl->plugin);
        impl->processing.store(false, std::memory_order_release);
    }
}

std::uint64_t ClapPluginInstance::suppressedProcessBlockCount() const noexcept
{
    return impl->suppressedProcessBlocks.load(std::memory_order_relaxed);
}

void ClapPluginInstance::setIsolatedWorkerProcessing(bool isolated) noexcept
{
    impl->isolatedWorkerProcessing.store(isolated, std::memory_order_relaxed);
}

juce::Result ClapPluginInstance::preparationResult() const
{
    using Failure = Impl::PreparationFailure;
    switch (impl->preparationFailure.load(std::memory_order_acquire))
    {
        case Failure::requiresRealtime: return juce::Result::fail("The CLAP processor requires real-time processing and cannot run in offline export.");
        case Failure::renderingMode: return juce::Result::fail("The CLAP processor rejected the requested rendering mode.");
        case Failure::activation: return juce::Result::fail("The CLAP processor rejected audio activation.");
        case Failure::mainThread: return juce::Result::fail("The CLAP activation main thread is unavailable.");
        case Failure::none: break;
    }
    return impl->active.load(std::memory_order_acquire) ? juce::Result::ok()
        : juce::Result::fail("The CLAP processor is not prepared for processing.");
}

double ClapPluginInstance::getTailLengthSeconds() const
{
    if (impl->tail == nullptr)
        return 0.0;
    const auto query = [this]
    {
        return impl->tail->get(impl->plugin);
    };
    auto samples = std::uint32_t {};
    const auto* messages =
        juce::MessageManager::getInstanceWithoutCreating();
    if (messages != nullptr && messages->isThisTheMessageThread())
        samples = query();
    else if (auto result = juce::MessageManager::callSync(query);
             result.has_value())
        samples = *result;
    if (samples >= static_cast<std::uint32_t>(INT32_MAX))
        return std::numeric_limits<double>::infinity();
    return static_cast<double>(samples) / impl->sampleRate;
}

bool ClapPluginInstance::acceptsMidi() const
{
    return impl != nullptr && impl->acceptsMidiInput;
}

bool ClapPluginInstance::producesMidi() const
{
    return impl != nullptr && impl->producesMidiOutput;
}

juce::AudioProcessorEditor* ClapPluginInstance::createEditor()
{
    return new juce::GenericAudioProcessorEditor(*this);
}

bool ClapPluginInstance::hasEditor() const
{
    return true;
}

int ClapPluginInstance::getNumPrograms()
{
    return 1;
}

int ClapPluginInstance::getCurrentProgram()
{
    return 0;
}

void ClapPluginInstance::setCurrentProgram(int)
{
}

const juce::String ClapPluginInstance::getProgramName(int)
{
    return "Default";
}

void ClapPluginInstance::changeProgramName(int, const juce::String&)
{
}

void ClapPluginInstance::getStateInformation(
    juce::MemoryBlock& destination)
{
    if (const auto result = saveValidatedState(destination);
        result.failed())
    {
        logError(
            "clap.state",
            result.getErrorMessage());
    }
}

void ClapPluginInstance::setStateInformation(const void* data, int size)
{
    if (const auto result = restoreValidatedState(data, size);
        result.failed())
    {
        logError(
            "clap.state",
            result.getErrorMessage());
    }
}

juce::Result ClapPluginInstance::saveValidatedState(
    juce::MemoryBlock& destination)
{
    destination.reset();
    if (impl->state == nullptr)
        return juce::Result::ok();

    const auto save = [this, &destination]
    {
        if (impl->hasDirtyProcessParameters())
        {
            const auto wasActive =
                impl->active.load(std::memory_order_acquire);
            if (!wasActive)
                prepareToPlay(
                    impl->sampleRate,
                    impl->maximumBlockSize);
            juce::AudioBuffer<float> silence(
                std::max({
                    1,
                    getTotalNumInputChannels(),
                    getTotalNumOutputChannels()
                }),
                std::max(
                    1,
                    std::min(64, impl->maximumBlockSize)));
            silence.clear();
            juce::MidiBuffer midi;
            processBlock(silence, midi);
            if (!wasActive)
                releaseResources();
            if (impl->hasDirtyProcessParameters())
                return juce::Result::fail(
                    "The CLAP plugin did not accept a process-only parameter before save.");
        }
        impl->flushParameters(true);
        juce::MemoryBlock candidate;
        juce::MemoryOutputStream output(candidate, true);
        clap_ostream_t stream {
            &output,
            [](const clap_ostream_t* value,
               const void* data,
               std::uint64_t size) -> std::int64_t
            {
                auto* target = static_cast<juce::MemoryOutputStream*>(
                    value->ctx);
                return target->write(
                           data,
                           static_cast<std::size_t>(size))
                    ? static_cast<std::int64_t>(size)
                    : -1;
            }
        };
        const auto saved = impl->state->save(
            impl->plugin,
            &stream);
        output.flush();
        if (!saved || candidate.isEmpty())
            return juce::Result::fail(
                "The CLAP plugin failed to save complete state.");

        if (const auto validation =
                impl->validateSavedState(candidate);
            validation.failed())
            return validation;
        destination = std::move(candidate);
        impl->stateDirty.store(false, std::memory_order_release);
        return juce::Result::ok();
    };
    const auto* messages =
        juce::MessageManager::getInstanceWithoutCreating();
    if (messages != nullptr && messages->isThisTheMessageThread())
        return save();
    const auto result = juce::MessageManager::callSync(save);
    return result.has_value()
        ? *result
        : juce::Result::fail(
              "The CLAP state save main thread is unavailable.");
}

juce::Result ClapPluginInstance::restoreValidatedState(
    const void* data,
    int size)
{
    if (impl->state == nullptr)
        return juce::Result::ok();
    if (data == nullptr || size <= 0)
        return juce::Result::fail("CLAP state data is empty.");

    const auto load = [this, data, size]
    {
        impl->lifecycleChanging.store(true, std::memory_order_seq_cst);
        impl->waitForAudioCalls();
        juce::MemoryInputStream input(
            data,
            static_cast<std::size_t>(size),
            false);
        clap_istream_t stream {
            &input,
            [](const clap_istream_t* value,
               void* destination,
               std::uint64_t bytes) -> std::int64_t
            {
                auto* source =
                    static_cast<juce::MemoryInputStream*>(
                        value->ctx);
                const auto requested = static_cast<int>(
                    std::min<std::uint64_t>(
                        bytes,
                        static_cast<std::uint64_t>(INT_MAX)));
                return static_cast<std::int64_t>(
                    source->read(destination, requested));
            }
        };
        if (!impl->state->load(impl->plugin, &stream))
        {
            impl->lifecycleChanging.store(
                false,
                std::memory_order_seq_cst);
            return juce::Result::fail(
                "The CLAP plugin rejected restored state.");
        }
        impl->refreshParameters();
        if (impl->active.load(std::memory_order_acquire))
        {
            Impl::Host::AudioThreadScope audioThread;
            impl->plugin->reset(impl->plugin);
        }
        impl->steadyTime = 0;
        impl->stateDirty.store(false, std::memory_order_release);
        impl->lifecycleChanging.store(false, std::memory_order_seq_cst);
        return juce::Result::ok();
    };
    const auto* messages =
        juce::MessageManager::getInstanceWithoutCreating();
    if (messages != nullptr && messages->isThisTheMessageThread())
        return load();
    const auto result = juce::MessageManager::callSync(load);
    return result.has_value()
        ? *result
        : juce::Result::fail(
              "The CLAP state load main thread is unavailable.");
}

bool ClapPluginInstance::supportsSampleAccurateAutomation(
    std::span<const PluginBridgeParameterEvent> events,
    int numSamples) const noexcept
{
    if (!impl->beginProcessCall(isNonRealtime() || impl->isolatedWorkerProcessing.load(std::memory_order_relaxed)))
        return false;

    struct SupportScope
    {
        ~SupportScope()
        {
            count.fetch_sub(1, std::memory_order_seq_cst);
        }
        std::atomic<int>& count;
    } supportScope { impl->processCallsInFlight };
    for (const auto& event : events)
    {
        if (event.parameterIndex
                >= static_cast<std::uint32_t>(
                    impl->parameters.size())
            || impl->parameters[
                   static_cast<std::size_t>(
                       event.parameterIndex)]->isRemoved())
            return false;
    }
    return automationFitsCapacity(
        events,
        numSamples,
        Impl::maximumScheduledAutomationEvents);
}

void ClapPluginInstance::processBlockWithAutomation(
    juce::AudioBuffer<float>& audio,
    juce::MidiBuffer& midi,
    std::span<const PluginBridgeParameterEvent> events) noexcept
{
    if (!impl->beginProcessCall(isNonRealtime() || impl->isolatedWorkerProcessing.load(std::memory_order_relaxed)))
    {
        impl->suppressedProcessBlocks.fetch_add(1, std::memory_order_relaxed);
        audio.clear();
        return;
    }
    struct AutomationScope
    {
        ~AutomationScope()
        {
            count.fetch_sub(1, std::memory_order_seq_cst);
        }
        std::atomic<int>& count;
    } automationScope { impl->processCallsInFlight };
    struct LifecycleAdmissionScope
    {
        explicit LifecycleAdmissionScope(const Impl* current)
            : previous(Impl::lifecycleAdmissionOwner)
        {
            Impl::lifecycleAdmissionOwner = current;
        }
        ~LifecycleAdmissionScope()
        {
            Impl::lifecycleAdmissionOwner = previous;
        }
        const Impl* previous;
    } lifecycleAdmissionScope { impl.get() };

    auto requiresFallback = !automationFitsCapacity(
        events,
        audio.getNumSamples(),
        Impl::maximumScheduledAutomationEvents);
    auto invalidEvents = std::uint64_t { 0 };
    for (const auto& event : events)
    {
        if (event.parameterIndex
                >= static_cast<std::uint32_t>(
                    impl->parameters.size())
            || impl->parameters[
                   static_cast<std::size_t>(
                       event.parameterIndex)]->isRemoved())
        {
            requiresFallback = true;
            ++invalidEvents;
        }
    }
    if (invalidEvents > 0)
        impl->scheduledAutomationEventsDropped.fetch_add(
            invalidEvents,
            std::memory_order_relaxed);
    if (requiresFallback)
    {
        impl->processAutomationFallback(
            *this,
            audio,
            midi,
            events);
        return;
    }

    struct ScheduledAutomationScope
    {
        ~ScheduledAutomationScope()
        {
            count = 0;
        }
        std::uint32_t& count;
    } scheduledScope { impl->scheduledAutomationEventCount };
    impl->scheduledAutomationEventCount = 0;
    const auto append = [this](std::uint32_t parameterIndex,
                               int sampleOffset,
                               float value)
    {
        jassert(parameterIndex
            < static_cast<std::uint32_t>(
                impl->parameters.size()));
        jassert(impl->scheduledAutomationEventCount
            < impl->scheduledAutomationEvents.size());
        const auto* parameter =
            impl->parameters[static_cast<std::size_t>(
                parameterIndex)];
        auto& scheduled = impl->scheduledAutomationEvents[
            impl->scheduledAutomationEventCount++];
        scheduled = {};
        scheduled.header.size = sizeof(scheduled);
        scheduled.header.time = static_cast<std::uint32_t>(
            sampleOffset);
        scheduled.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        scheduled.header.type = CLAP_EVENT_PARAM_VALUE;
        scheduled.param_id = parameter->info.id;
        scheduled.cookie = parameter->info.cookie;
        scheduled.note_id = -1;
        scheduled.port_index = -1;
        scheduled.channel = -1;
        scheduled.key = -1;
        scheduled.value = parameter->plainForNormalized(value);
    };

    for (const auto& event : events)
    {
        const auto start = boundedEventOffset(
            event.sampleOffset,
            audio.getNumSamples() - 1);
        if ((event.flags & PluginBridgeParameterEvent::rampFlag)
                != 0
            && event.rampEndOffset > event.sampleOffset)
        {
            const auto end = boundedEventOffset(
                event.rampEndOffset,
                audio.getNumSamples() - 1);
            const auto duration = static_cast<double>(
                event.rampEndOffset - event.sampleOffset);
            for (auto sample = start; sample <= end; ++sample)
            {
                const auto progress = static_cast<float>(
                    (static_cast<double>(sample)
                     - static_cast<double>(event.sampleOffset))
                    / duration);
                append(
                    event.parameterIndex,
                    sample,
                    event.value
                        + (event.rampEndValue - event.value)
                            * progress);
            }
        }
        else
        {
            append(
                event.parameterIndex,
                start,
                event.value);
        }
    }
    for (const auto& event : events)
    {
        if (event.parameterIndex
            >= static_cast<std::uint32_t>(
                impl->parameters.size()))
            continue;
        auto* parameter = impl->parameters[
            static_cast<std::size_t>(event.parameterIndex)];
        parameter->updateFromPlugin(
            parameter->plainForNormalized(
                (event.flags & PluginBridgeParameterEvent::rampFlag)
                        != 0
                    ? event.rampEndValue
                    : event.value));
    }
    processBlock(audio, midi);
}

bool ClapPluginInstance::processBlockWithAutomationOrFallback(
    juce::AudioBuffer<float>& audio,
    juce::MidiBuffer& midi,
    std::span<const PluginBridgeParameterEvent> events) noexcept
{
    processBlockWithAutomation(audio, midi, events);
    return true;
}

void ClapPluginInstance::timerCallback()
{
    if (impl != nullptr && impl->plugin != nullptr)
        impl->drainMainThread(*this);
}

void ClapPluginInstance::fillInPluginDescription(
    juce::PluginDescription& destination) const
{
    destination = impl->description;
    destination.numInputChannels = getTotalNumInputChannels();
    destination.numOutputChannels = getTotalNumOutputChannels();
}

bool ClapPluginInstance::isBusesLayoutSupported(
    const BusesLayout& layouts) const
{
    if (layouts.inputBuses.size() != static_cast<int>(impl->inputs.size())
        || layouts.outputBuses.size()
            != static_cast<int>(impl->outputs.size()))
        return false;
    for (int index = 0; index < layouts.inputBuses.size(); ++index)
        if (layouts.inputBuses[index].size()
            != static_cast<int>(
                impl->inputs[static_cast<std::size_t>(index)].channels))
            return false;
    for (int index = 0; index < layouts.outputBuses.size(); ++index)
        if (layouts.outputBuses[index].size()
            != static_cast<int>(
                impl->outputs[static_cast<std::size_t>(index)].channels))
            return false;
    return true;
}
}
