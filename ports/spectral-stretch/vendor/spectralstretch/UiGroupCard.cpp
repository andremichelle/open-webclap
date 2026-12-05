#include "UiGroupCard.h"

UiGroupCard::UiGroupCard (juce::String groupID, juce::String headerText)
    : title (std::move (headerText))
{
    setComponentID (groupID);
    setOpaque (false);

    header.setComponentID (groupID + "_header");
    header.setText (title, juce::dontSendNotification);
    header.setFont (juce::Font (juce::FontOptions (9.5f)).boldened());
    header.setColour (juce::Label::textColourId, UiTheme::text);
    header.setJustificationType (juce::Justification::centredLeft);
    header.setInterceptsMouseClicks (false, false);
    addAndMakeVisible (header);
}

void UiGroupCard::setHeaderHeight (int height)
{
    headerHeight = juce::jmax (8, height);
    resized();
}

void UiGroupCard::setHeroGroup (bool isHero)
{
    heroGroup = isHero;
    repaint();
}

void UiGroupCard::resized()
{
    header.setBounds (7, 0, juce::jmax (1, getWidth() - 13), headerHeight);
}

void UiGroupCard::paint (juce::Graphics& g)
{
    const auto r = getLocalBounds().toFloat();

    g.setColour (UiTheme::panel.withAlpha (0.55f));
    g.fillRoundedRectangle (r, 3.0f);
    g.setColour (UiTheme::line);
    g.drawRoundedRectangle (r.reduced (0.5f), 3.0f, 1.0f);

    // Header rule: heroes get a small magenta tick so the four important
    // groups are findable without losing the common header treatment.
    if (heroGroup)
    {
        g.setColour (UiTheme::accent);
        g.fillRect (juce::Rectangle<float> (2.0f, 2.0f, 2.0f,
                                            juce::jmax (2.0f, (float) headerHeight - 4.0f)));
    }
    g.setColour (UiTheme::line.withAlpha (0.8f));
    g.drawHorizontalLine (juce::jmax (1, headerHeight - 1), 4.0f, juce::jmax (4.0f, r.getWidth() - 4.0f));
}
