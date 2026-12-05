#include "UiLookAndFeel.h"

namespace UiKnob
{
    juce::Colour arcColour (const juce::Slider& slider)
    {
        return slider.findColour (juce::Slider::rotarySliderFillColourId);
    }

    bool drawsArc (const juce::Slider& slider)
    {
        return ! (bool) slider.getProperties().getWithDefault ("noArc", false);
    }

    float arcFrom (const juce::Slider& slider)
    {
        return juce::jlimit (0.0f, 1.0f,
                             (float) (double) slider.getProperties().getWithDefault ("arcFrom", 0.0));
    }

    bool hasVisibleArc (juce::Slider& slider)
    {
        if (! drawsArc (slider))
            return false;
        const float pos = (float) slider.valueToProportionOfLength (slider.getValue());
        return std::abs (pos - arcFrom (slider)) > 1.0e-4f;
    }

    juce::Colour discColour (const juce::Slider& slider)
    {
        return (bool) slider.getProperties().getWithDefault ("heroStyle", false)
                   ? juce::Colours::white
                   : UiTheme::panel;
    }

    juce::Colour markerColour (const juce::Slider& slider)
    {
        return (bool) slider.getProperties().getWithDefault ("heroStyle", false)
                   ? juce::Colours::black
                   : arcColour (slider);
    }
}

UiLookAndFeel::UiLookAndFeel()
{
    setColourScheme (juce::LookAndFeel_V4::getDarkColourScheme());

    setColour (juce::Slider::backgroundColourId, UiTheme::panel);
    setColour (juce::Slider::rotarySliderOutlineColourId, UiTheme::line);
    setColour (juce::Slider::rotarySliderFillColourId, UiTheme::accent);
    setColour (juce::Slider::thumbColourId, UiTheme::text);
    setColour (juce::Slider::textBoxTextColourId, UiTheme::text);
    setColour (juce::Slider::textBoxBackgroundColourId, UiTheme::panel);
    setColour (juce::Slider::textBoxOutlineColourId, UiTheme::line);

    setColour (juce::Label::textColourId, UiTheme::text);
    setColour (juce::Label::backgroundColourId, juce::Colours::transparentBlack);

    setColour (juce::ComboBox::backgroundColourId, UiTheme::panel);
    setColour (juce::ComboBox::textColourId, UiTheme::text);
    setColour (juce::ComboBox::outlineColourId, UiTheme::line);
    setColour (juce::ComboBox::arrowColourId, UiTheme::muted);
    setColour (juce::ComboBox::focusedOutlineColourId, UiTheme::accent);
    setColour (juce::ComboBox::buttonColourId, UiTheme::panel);

    setColour (juce::PopupMenu::backgroundColourId, UiTheme::panel);
    setColour (juce::PopupMenu::textColourId, UiTheme::text);
    setColour (juce::PopupMenu::highlightedBackgroundColourId, UiTheme::accent);
    setColour (juce::PopupMenu::highlightedTextColourId, UiTheme::bg);

    setColour (juce::ToggleButton::textColourId, UiTheme::text);
    setColour (juce::ToggleButton::tickColourId, UiTheme::accent);
    setColour (juce::ToggleButton::tickDisabledColourId, UiTheme::muted);
}

namespace
{
    constexpr int kTooltipPadY = 6;
}

juce::TextLayout UiLookAndFeel::layoutTooltip (const juce::String& text)
{
    juce::AttributedString s;
    s.setJustification (juce::Justification::centred);
    s.append (text, juce::Font (juce::FontOptions (13.0f)).boldened(), UiTheme::text);

    juce::TextLayout layout;
    layout.createLayoutWithBalancedLineLengths (
        s, (float) (kTooltipMaxWidth - kTooltipPadding));
    return layout;
}

juce::Rectangle<int> UiLookAndFeel::getTooltipBounds (const juce::String& tipText,
                                                      juce::Point<int> screenPos,
                                                      juce::Rectangle<int> parentArea)
{
    const auto layout = layoutTooltip (tipText);
    const int w = juce::jmin (kTooltipMaxWidth,
                              juce::roundToInt (layout.getWidth()) + kTooltipPadding);
    const int h = juce::roundToInt (layout.getHeight()) + kTooltipPadY;

    return juce::Rectangle<int> (screenPos.x > parentArea.getCentreX()
                                     ? screenPos.x - (w + 12) : screenPos.x + 24,
                                 screenPos.y > parentArea.getCentreY()
                                     ? screenPos.y - (h + 6) : screenPos.y + 6,
                                 w, h)
               .constrainedWithin (parentArea);
}

void UiLookAndFeel::drawTooltip (juce::Graphics& g, const juce::String& text,
                                 int width, int height)
{
    const juce::Rectangle<int> bounds (width, height);
    constexpr float cornerSize = 5.0f;

    g.setColour (findColour (juce::TooltipWindow::backgroundColourId));
    g.fillRoundedRectangle (bounds.toFloat(), cornerSize);

    g.setColour (findColour (juce::TooltipWindow::outlineColourId));
    g.drawRoundedRectangle (bounds.toFloat().reduced (0.5f), cornerSize, 1.0f);

    layoutTooltip (text).draw (g, bounds.toFloat());
}

void UiLookAndFeel::drawRotarySlider (juce::Graphics& g, int x, int y, int width, int height,
                                      float sliderPos, float rotaryStartAngle,
                                      float rotaryEndAngle, juce::Slider& slider)
{
    const auto bounds = juce::Rectangle<int> (x, y, width, height).toFloat();
    const float diameter = juce::jmin (bounds.getWidth(), bounds.getHeight());
    const auto disc = juce::Rectangle<float> (0.0f, 0.0f, diameter, diameter)
                          .withCentre (bounds.getCentre());

    const float radius = diameter * 0.5f;
    const float rim    = juce::jmax (1.0f, diameter * 0.035f);
    const float inner  = radius - rim;
    const float angle  = rotaryStartAngle + sliderPos * (rotaryEndAngle - rotaryStartAngle);

    const auto accent = UiKnob::arcColour (slider);
    const auto discFill = UiKnob::discColour (slider);
    const auto marker = UiKnob::markerColour (slider);

    // White disc for the four heroes, dark disc for every other tier.
    g.setColour (discFill);
    g.fillEllipse (disc);
    g.setColour (UiTheme::line);
    g.drawEllipse (disc.reduced (rim * 0.5f), rim);

    // Value arc from the meaningful floor (`arcFrom`) to the current value.
    // An empty arc at the floor is intentional: no full ring.
    if (inner > 2.0f && UiKnob::drawsArc (slider))
    {
        const float fromAngle = rotaryStartAngle
                              + UiKnob::arcFrom (slider) * (rotaryEndAngle - rotaryStartAngle);
        if (std::abs (fromAngle - angle) > 1.0e-4f)
        {
            juce::Path arc;
            arc.addCentredArc (disc.getCentreX(), disc.getCentreY(), inner, inner,
                               0.0f, juce::jmin (fromAngle, angle), juce::jmax (fromAngle, angle), true);
            g.setColour (accent);
            g.strokePath (arc, juce::PathStrokeType (juce::jmax (2.0f, diameter * 0.07f),
                                                     juce::PathStrokeType::curved,
                                                     juce::PathStrokeType::rounded));
        }
    }

    // Pointer from the centre to the rim: black on a hero, accent elsewhere.
    const float pointerLength = inner * 0.72f;
    const juce::Point<float> tip (disc.getCentreX() + pointerLength * std::sin (angle),
                                  disc.getCentreY() - pointerLength * std::cos (angle));
    g.setColour (marker);
    g.drawLine (juce::Line<float> (disc.getCentre(), tip), juce::jmax (1.5f, diameter * 0.035f));
}

void UiLookAndFeel::drawComboBox (juce::Graphics& g, int width, int height, bool,
                                  int, int, int, int, juce::ComboBox&)
{
    const auto r = juce::Rectangle<int> (0, 0, width, height);
    g.setColour (UiTheme::panel);
    g.fillRect (r);
    g.setColour (UiTheme::line);
    g.drawRect (r, 1);

    // Small downward triangle on the right.
    const float cx = (float) width - 12.0f;
    const float cy = (float) height * 0.5f;
    juce::Path arrow;
    arrow.addTriangle (cx - 4.0f, cy - 2.0f, cx + 4.0f, cy - 2.0f, cx, cy + 3.0f);
    g.setColour (UiTheme::muted);
    g.fillPath (arrow);
}

void UiLookAndFeel::positionComboBoxText (juce::ComboBox& box, juce::Label& label)
{
    label.setBounds (4, 1, box.getWidth() - 20, box.getHeight() - 2);
    label.setFont (getComboBoxFont (box));
}

void UiLookAndFeel::drawToggleButton (juce::Graphics& g, juce::ToggleButton& button,
                                       bool highlighted, bool down)
{
    auto r = button.getLocalBounds().toFloat();
    const float boxSize = juce::jmin (r.getHeight() - 4.0f, 22.0f);
    // Left-aligned tick box in the header; the text follows it.
    const auto box = juce::Rectangle<float> (r.getX() + 2.0f,
                                             r.getCentreY() - boxSize * 0.5f,
                                             boxSize, boxSize);

    g.setColour (button.getToggleState() ? UiTheme::accent : UiTheme::panel);
    g.fillRect (box);
    g.setColour (highlighted || down ? UiTheme::accent : UiTheme::line);
    g.drawRect (box, 1.0f);

    if (button.getButtonText().isNotEmpty())
    {
        g.setColour (UiTheme::text);
        g.setFont (juce::Font (juce::FontOptions (11.0f)));
        g.drawText (button.getButtonText(),
                    r.withTrimmedLeft (boxSize + 4.0f).reduced (2.0f, 0.0f),
                    juce::Justification::centredLeft, true);
    }
}

juce::Font UiLookAndFeel::getLabelFont (juce::Label&)
{
    return juce::Font (juce::FontOptions (11.0f));
}

juce::Font UiLookAndFeel::getComboBoxFont (juce::ComboBox& box)
{
    // The editor sets a per-combo font height so the narrow
    // 800x450 cards keep the selected text readable without growing the dials.
    const float height = (float) (double) box.getProperties().getWithDefault ("fontHeight", 11.0);
    return juce::Font (juce::FontOptions (height));
}
