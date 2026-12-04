#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

// UiLookAndFeel — the fresh SpectralStretch UI theme.
//
// Dark, flat, CIRCULAR rotary knobs, sharp (radius 0) combo boxes and
// toggles. All visible text is ASCII; the labels themselves live in
// UiEditor. The normal accent is MAGENTA; the small/niche dials use a WHITE
// accent instead. The four heroes are a WHITE disc
// with a BLACK marker and a magenta arc (no ring); the arc starts at the
// meaningful floor (`arcFrom`) and Seed draws no arc (`noArc`). There is
// no green in the theme.
namespace UiTheme
{
    const juce::Colour bg          (0xff1b1b1e);   // editor background
    const juce::Colour panel       (0xff242428);   // control fill
    const juce::Colour line        (0xff3c3c44);   // borders / tracks
    const juce::Colour text        (0xffe7e7ea);   // labels / values
    const juce::Colour muted       (0xff8b8b94);   // captions / units
    const juce::Colour accent      (0xffe23bd0);   // magenta: normal knobs / arcs / playhead
    const juce::Colour accentWhite (0xffffffff);   // white: small/niche dials only
}

// How a rotary is drawn, derived from the display properties the editor sets on
// the slider. Exposed so gui_tests can gate the style without pixel comparison.
namespace UiKnob
{
    juce::Colour arcColour (const juce::Slider&);      // arc + (non-hero) marker
    juce::Colour discColour (const juce::Slider&);     // white for heroes, dark otherwise
    juce::Colour markerColour (const juce::Slider&);   // black on heroes, accent otherwise
    float arcFrom (const juce::Slider&);               // meaningful floor, 0..1
    bool drawsArc (const juce::Slider&);               // false for Seed (`noArc`)
    bool hasVisibleArc (juce::Slider&);                // a non-empty arc at the current value
}

class UiLookAndFeel : public juce::LookAndFeel_V4
{
public:
    UiLookAndFeel();

    // Hover tooltips wrap inside this width (including the 14 px padding), so
    // a longer technical tip is shown in a few lines instead of being cut at
    // the JUCE default. layoutTooltip() is the exact layout the window uses.
    static constexpr int kTooltipMaxWidth = 420;
    static constexpr int kTooltipPadding = 14;
    static juce::TextLayout layoutTooltip (const juce::String& text);

    juce::Rectangle<int> getTooltipBounds (const juce::String& tipText,
                                           juce::Point<int> screenPos,
                                           juce::Rectangle<int> parentArea) override;
    void drawTooltip (juce::Graphics&, const juce::String& text,
                      int width, int height) override;

    // Circular knob: flat disc, 1px rim, arc from the meaningful floor and a pointer.
    void drawRotarySlider (juce::Graphics&, int x, int y, int width, int height,
                           float sliderPosProportional, float rotaryStartAngle,
                           float rotaryEndAngle, juce::Slider&) override;

    void drawComboBox (juce::Graphics&, int width, int height, bool isButtonDown,
                       int buttonX, int buttonY, int buttonW, int buttonH,
                       juce::ComboBox&) override;
    void positionComboBoxText (juce::ComboBox&, juce::Label&) override;

    void drawToggleButton (juce::Graphics&, juce::ToggleButton&,
                           bool shouldDrawButtonAsHighlighted,
                           bool shouldDrawButtonAsDown) override;

    juce::Font getLabelFont (juce::Label&) override;
    juce::Font getComboBoxFont (juce::ComboBox&) override;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (UiLookAndFeel)
};
