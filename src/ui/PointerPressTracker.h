#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

namespace studio
{
// Remembers the last component pressed with the pointer inside an owner so Space keeps controlling the
// transport after a mouse click, while keyboard-focused controls still activate with Space.
class PointerPressTracker final : public juce::MouseListener
{
public:
    explicit PointerPressTracker(juce::Component& ownerToTrack) : owner(ownerToTrack)
    {
        owner.addMouseListener(this, true);
    }

    ~PointerPressTracker() override { owner.removeMouseListener(this); }

    void mouseDown(const juce::MouseEvent& event) override { lastPressed = event.originalComponent; }

    [[nodiscard]] bool pressedWithin(const juce::Component& component) const
    {
        const auto* pressed = lastPressed.getComponent();
        return pressed != nullptr && (pressed == &component || component.isParentOf(pressed));
    }

    void clear() { lastPressed = nullptr; }

private:
    juce::Component& owner;
    juce::Component::SafePointer<juce::Component> lastPressed;

    JUCE_DECLARE_NON_COPYABLE(PointerPressTracker)
};
}
