#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include "UiLookAndFeel.h"

// UiGroupCard — the visible container of one functional group.
//
// A dark panel with a 1 px border, a header strip carrying the group name and
// the group's controls as direct children. The component ID is the group ID
// (`group_motion`, ...) and the header label is `<groupID>_header`, so the GUI
// tests can assert containment and the exact header text. Purely presentational:
// the controls' parameter bindings live in the editor.
class UiGroupCard : public juce::Component
{
public:
    UiGroupCard (juce::String groupID, juce::String headerText);

    void paint (juce::Graphics&) override;
    void resized() override;

    void setHeaderHeight (int height);
    void setHeroGroup (bool isHero);

    juce::Label header;

private:
    juce::String title;
    int headerHeight = 10;
    bool heroGroup = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (UiGroupCard)
};
