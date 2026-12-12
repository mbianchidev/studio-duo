#include "MetronomeVolumeComponent.h"

#include "StudioTheme.h"

#include <cmath>

namespace studio
{
MetronomeVolumeComponent::MetronomeVolumeComponent(float level, float accentLevel)
{
    heading.setText("Metronome volume", juce::dontSendNotification);
    heading.setFont(juce::Font(juce::FontOptions(14.0f, juce::Font::bold)));
    heading.setColour(juce::Label::textColourId, juce::Colour(StudioColours::text));
    addAndMakeVisible(heading);
    initialiseRow(levelLabel, levelSlider, "metronome.level", "Click", level);
    initialiseRow(accentLabel, accentSlider, "metronome.accentLevel", "Accent", accentLevel);
    setSize(300, 104);
}

void MetronomeVolumeComponent::initialiseRow(juce::Label& label,
                                             juce::Slider& slider,
                                             const juce::String& id,
                                             const juce::String& title,
                                             float value)
{
    label.setText(title, juce::dontSendNotification);
    label.setColour(juce::Label::textColourId, juce::Colour(StudioColours::secondaryText));
    addAndMakeVisible(label);

    slider.setComponentID(id);
    slider.setTitle(title + " volume");
    slider.setTooltip(title + " volume from 0 to 100 percent");
    slider.setSliderStyle(juce::Slider::LinearHorizontal);
    slider.setTextBoxStyle(juce::Slider::TextBoxRight, false, 56, 22);
    slider.setRange(0.0, 100.0, 1.0);
    slider.setTextValueSuffix("%");
    slider.setValue(std::round(juce::jlimit(0.0f, 1.0f, value) * 100.0f), juce::dontSendNotification);
    slider.setChangeNotificationOnlyOnRelease(true);
    slider.setWantsKeyboardFocus(true);
    slider.onValueChange = [this] { notify(); };
    label.attachToComponent(&slider, true);
    addAndMakeVisible(slider);
}

float MetronomeVolumeComponent::level() const noexcept
{
    return static_cast<float>(levelSlider.getValue() / 100.0);
}

float MetronomeVolumeComponent::accentLevel() const noexcept
{
    return static_cast<float>(accentSlider.getValue() / 100.0);
}

void MetronomeVolumeComponent::notify()
{
    if (onChange)
        onChange(level(), accentLevel());
}

void MetronomeVolumeComponent::resized()
{
    auto area = getLocalBounds().reduced(10, 8);
    heading.setBounds(area.removeFromTop(24));
    area.removeFromTop(4);
    constexpr int labelWidth = 60;
    levelSlider.setBounds(area.removeFromTop(28).withTrimmedLeft(labelWidth));
    area.removeFromTop(4);
    accentSlider.setBounds(area.removeFromTop(28).withTrimmedLeft(labelWidth));
}
}
