#pragma once

#include <juce_audio_devices/juce_audio_devices.h>

#include <optional>
#include <vector>

namespace studio
{
inline constexpr int maximumHardwareAudioChannels = 256;
inline constexpr int defaultOutputChannelsNeeded = 2;

struct AudioDeviceTypeAvailability
{
    juce::String typeName;
    bool hasInputDevices = false;
    bool hasOutputDevices = false;
};

[[nodiscard]] juce::String preferredAsioDeviceName(
    const juce::StringArray& deviceNames);
[[nodiscard]] juce::StringArray orderedAsioDeviceNames(
    const juce::StringArray& deviceNames,
    juce::String deviceNameToTryLast = {});
[[nodiscard]] juce::AudioDeviceManager::AudioDeviceSetup
preferredAsioDeviceSetup(const juce::String& deviceName);
[[nodiscard]] juce::String preferredAvailableAudioDeviceType(
    const juce::String& currentType,
    const std::vector<AudioDeviceTypeAvailability>& deviceTypes,
    bool deviceIsOpen = true);
[[nodiscard]] juce::StringArray windowsFallbackDeviceTypeOrder(
    const std::vector<AudioDeviceTypeAvailability>& deviceTypes);
[[nodiscard]] std::optional<juce::BigInteger> inputChannelsIncluding(
    const juce::BigInteger& activeChannels,
    int availableChannels,
    int firstChannel,
    int channelCount);
[[nodiscard]] int callbackChannelIndex(
    const juce::BigInteger& activeChannels,
    int physicalChannel) noexcept;
[[nodiscard]] juce::String audioDeviceConfigurationSignature(
    const juce::AudioDeviceManager& manager, bool midiAvailable = true);
[[nodiscard]] juce::Result probeNativeAudioDeviceSetup(
    const juce::XmlElement& setup);

class StudioAudioDeviceManager final : public juce::AudioDeviceManager
{
public:
    StudioAudioDeviceManager();

    [[nodiscard]] juce::Result initialiseStudioAudio();
    [[nodiscard]] juce::Result initialiseStudioAudio(
        const juce::XmlElement* savedSetup, bool checkDrivers);
    [[nodiscard]] juce::Result saveCurrentSetup() const;
    [[nodiscard]] juce::String takeStartupNotice();
    void prepareDeviceTypesForSettings();
    [[nodiscard]] juce::Result enableInputChannels(
        int firstChannel, int channelCount);

private:
    [[nodiscard]] juce::String initialiseCheckedSetup(
        const juce::XmlElement& setup);
#if JUCE_WINDOWS
    [[nodiscard]] juce::Result initialiseAsioDevices(
        const juce::StringArray& deviceNames,
        const juce::String& deviceNameToTryLast);
    [[nodiscard]] juce::Result initialiseWindowsAudioFallback(
        const juce::String& preferredFailure);
    [[nodiscard]] juce::String openWindowsAudioType(
        const juce::String& typeName, bool& outputOnly);
#endif
    void addWindowsFallbackDeviceTypes();
    void markDeviceTypesScanned() noexcept;

    juce::File settingsFile;
    juce::String startupNotice;
    bool deviceTypesScanned = false;
    bool performDriverChecks = true;
#if JUCE_WINDOWS
    bool windowsFallbackDeviceTypesAdded = false;
#endif
};
}
