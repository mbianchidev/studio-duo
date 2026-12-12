#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

#include <functional>

namespace studio
{
class MetronomeVolumeComponent final : public juce::Component
{
public:
    MetronomeVolumeComponent(float level, float accentLevel);

    [[nodiscard]] float level() const noexcept;
    [[nodiscard]] float accentLevel() const noexcept;

    std::function<void(float level, float accentLevel)> onChange;

    void resized() override;

private:
    void initialiseRow(juce::Label& label,
                       juce::Slider& slider,
                       const juce::String& id,
                       const juce::String& title,
                       float value);
    void notify();

    juce::Label heading;
    juce::Label levelLabel;
    juce::Label accentLabel;
    juce::Slider levelSlider;
    juce::Slider accentSlider;
};
}
