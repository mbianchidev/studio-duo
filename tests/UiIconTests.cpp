#include "TestHarness.h"
#include "TestSuites.h"

#include "ui/MetronomeVolumeComponent.h"
#include "ui/PointerPressTracker.h"
#include "ui/StudioIconButton.h"
#include "ui/StudioPanControl.h"

#include <cmath>

void uiIconTests()
{
    for (const auto icon : studio::allStudioIcons)
    {
        const auto path = studio::createStudioIconPath(icon);
        const auto bounds = path.getBounds();
        expect(!path.isEmpty(), "Every Studio icon has drawable geometry.");
        expect(std::isfinite(bounds.getX())
                   && std::isfinite(bounds.getY())
                   && std::isfinite(bounds.getRight())
                   && std::isfinite(bounds.getBottom()),
               "Studio icon bounds are finite.");
        expect(bounds.getX() >= 0.0f
                   && bounds.getY() >= 0.0f
                   && bounds.getRight() <= 24.0f
                   && bounds.getBottom() <= 24.0f,
               "Studio icon geometry stays inside the normalized canvas.");
    }

    studio::StudioIconButton button(
        studio::StudioIcon::play,
        "Play",
        "Play (Space)");
    expect(button.getButtonText().isEmpty(),
           "Icon buttons do not expose a visible text label.");
    expect(button.getTitle() == "Play",
           "Icon buttons expose an accessible title.");
    expect(button.getTooltip() == "Play (Space)",
           "Icon buttons preserve an explicit hover tooltip.");
    expect(button.getWantsKeyboardFocus(),
           "Icon buttons participate in keyboard focus.");
    expect(!button.getMouseClickGrabsKeyboardFocus(),
           "Clicking an icon button leaves focus so Space keeps controlling the transport.");
    button.setVisibleLabel("Play");
    button.setShowLabel(true);
    expect(button.isShowingLabel(),
           "Icon buttons can reveal a full label in expanded toolbars.");
    button.setShowLabel(false);
    expect(!button.isShowingLabel(),
           "Icon buttons return to icon-only mode in collapsed toolbars.");

    button.setClickingTogglesState(true);
    button.setToggleState(true, juce::dontSendNotification);
    expect(button.getToggleState(),
           "Icon buttons preserve ordinary JUCE toggle state.");

    button.setIcon(studio::StudioIcon::pause);
    button.setAccessibleLabel("Pause");
    button.setTooltip("Pause playback (Space)");
    expect(button.getIcon() == studio::StudioIcon::pause,
           "Stateful controls can replace their icon.");
    expect(button.getTitle() == "Pause"
               && button.getTooltip() == "Pause playback (Space)",
           "Stateful controls can replace their accessible name and tooltip.");

    studio::MetronomeVolumeComponent volume(0.65f, 1.0f);
    expect(std::abs(volume.level() - 0.65f) < 0.0001f
               && std::abs(volume.accentLevel() - 1.0f) < 0.0001f,
           "Metronome volume starts from the project click and accent levels.");
    float changedLevel = -1.0f;
    float changedAccent = -1.0f;
    volume.onChange = [&](float level, float accent)
    {
        changedLevel = level;
        changedAccent = accent;
    };
    juce::Slider* levelSlider = nullptr;
    juce::Slider* accentSlider = nullptr;
    for (auto* child : volume.getChildren())
    {
        if (child->getComponentID() == "metronome.level")
            levelSlider = dynamic_cast<juce::Slider*>(child);
        if (child->getComponentID() == "metronome.accentLevel")
            accentSlider = dynamic_cast<juce::Slider*>(child);
    }
    expect(levelSlider != nullptr && accentSlider != nullptr,
           "Metronome volume exposes click and accent sliders.");
    if (levelSlider != nullptr && accentSlider != nullptr)
    {
        levelSlider->setValue(30.0, juce::sendNotificationSync);
        expect(std::abs(changedLevel - 0.3f) < 0.0001f
                   && std::abs(changedAccent - 1.0f) < 0.0001f,
               "Changing click volume reports the new level and keeps the accent level.");
        accentSlider->setValue(150.0, juce::sendNotificationSync);
        expect(std::abs(changedAccent - 1.0f) < 0.0001f,
               "Accent volume is clamped to 100 percent.");
        accentSlider->setValue(45.0, juce::sendNotificationSync);
        expect(std::abs(changedLevel - 0.3f) < 0.0001f
                   && std::abs(changedAccent - 0.45f) < 0.0001f,
               "Changing accent volume reports both levels.");
    }

    {
        juce::Component owner;
        juce::Component pressed;
        juce::Component untouched;
        owner.addChildComponent(pressed);
        owner.addChildComponent(untouched);
        studio::PointerPressTracker tracker(owner);
        expect(!tracker.pressedWithin(pressed),
               "No control counts as pointer-pressed before any click.");
        const auto now = juce::Time::getCurrentTime();
        const juce::MouseEvent click(juce::Desktop::getInstance().getMainMouseSource(), {}, {},
                                     1.0f, 0.0f, 0.0f, 0.0f, 0.0f, &pressed, &pressed, now, {}, now, 1, false);
        tracker.mouseDown(click);
        expect(tracker.pressedWithin(pressed) && tracker.pressedWithin(owner)
                   && !tracker.pressedWithin(untouched),
               "A clicked control is recognised so Space stays a transport key instead of re-clicking it.");
        tracker.clear();
        expect(!tracker.pressedWithin(pressed),
               "Keyboard navigation clears the pointer press so Space activates focused controls again.");
    }

    const auto leftPan = studio::studioPanGeometry(
        { 0.0f, 0.0f, 100.0f, 20.0f },
        -0.5f);
    const auto rightPan = studio::studioPanGeometry(
        { 0.0f, 0.0f, 100.0f, 20.0f },
        0.5f);
    expect(std::abs(
               leftPan.fill.getRight()
               - leftPan.centreX) < 0.0001f
               && leftPan.fill.getX() < leftPan.centreX,
           "Left pan colour fills only from the knob to the centre.");
    expect(std::abs(
               rightPan.fill.getX()
               - rightPan.centreX) < 0.0001f
               && rightPan.fill.getRight() > rightPan.centreX,
           "Right pan colour fills only from the centre to the knob.");
}
