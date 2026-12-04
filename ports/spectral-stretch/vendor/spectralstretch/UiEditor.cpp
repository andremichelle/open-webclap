#include "UiEditor.h"
#include "PluginProcessor.h"

SpectralStretchEditor::SpectralStretchEditor (SpectralStretchAudioProcessor& p)
    : juce::AudioProcessorEditor (&p), processor (p), waveform (p), spectrograph (p),
      tooltipWindow (this, 700)
{
    setComponentID ("editor");
    setLookAndFeel (&lookAndFeel);
    setOpaque (true);
    setResizable (true, true);
    setResizeLimits (800, 450, 4096, 2400);

    titleLabel.setText ("SPECTRALSTRETCH", juce::dontSendNotification);
    titleLabel.setFont (juce::Font (juce::FontOptions (17.0f)).boldened());
    titleLabel.setColour (juce::Label::textColourId, UiTheme::text);
    titleLabel.setJustificationType (juce::Justification::centredLeft);
    addAndMakeVisible (titleLabel);

    statusLabel.setFont (juce::Font (juce::FontOptions (10.0f)));
    statusLabel.setColour (juce::Label::textColourId, UiTheme::muted);
    statusLabel.setJustificationType (juce::Justification::centredRight);
    addAndMakeVisible (statusLabel);

    addAndMakeVisible (waveform);
    addAndMakeVisible (spectrograph);

    dialZone.setComponentID ("dial_zone");
    addAndMakeVisible (dialZone);

    buildLayout();

    setSize (1120, 640);
    updateReadouts();
    // ONE 60 Hz display timer for the whole editor. The spectrograph
    // drains the hop-rate tap and advances its columns every tick; the waveform's
    // heavier snapshot/envelope copy stays on the 20 Hz data phase. Both repaint
    // from cached data on every tick.
    startTimerHz (kDisplayTickHz);
}

SpectralStretchEditor::~SpectralStretchEditor()
{
    stopTimer();
    setLookAndFeel (nullptr);
}

SpectralStretchEditor::Cell SpectralStretchEditor::buildControl (const juce::String& paramID,
                                                                 juce::Component& parent)
{
    Cell cell;
    cell.id = paramID;
    cell.tier = UiControlSpec::tierFor (paramID);

    auto* param = processor.apvts.getParameter (paramID);
    jassert (param != nullptr);
    if (param == nullptr)
        return cell;

    const auto tooltip = SpectralStretchAudioProcessor::getParameterTooltip (paramID);

    if (paramID != "enabled"
        && dynamic_cast<juce::AudioParameterBool*> (param) == nullptr)
    {
        // Name label above the control. Toggles (enabled, freeRunning) carry
        // their own button text instead, so they get no separate name label.
        cell.name = nameLabels.add (new juce::Label());
        cell.name->setText (UiControlSpec::shortName (paramID), juce::dontSendNotification);
        cell.name->setFont (juce::Font (juce::FontOptions (11.0f)));
        cell.name->setMinimumHorizontalScale (0.82f);
        cell.name->setColour (juce::Label::textColourId, UiTheme::text);
        cell.name->setJustificationType (juce::Justification::centred);
        cell.name->setTooltip (tooltip);
        cell.name->setInterceptsMouseClicks (false, false);
        parent.addAndMakeVisible (*cell.name);
    }

    if (auto* choice = dynamic_cast<juce::AudioParameterChoice*> (param))
    {
        auto* combo = combos.add (new juce::ComboBox());
        combo->setComponentID (paramID);
        combo->setTooltip (tooltip);
        combo->addItemList (choice->choices, 1);
        combo->setJustificationType (juce::Justification::centredLeft);
        combo->getProperties().set ("fontHeight", 11.0);
        parent.addAndMakeVisible (*combo);
        comboAttachments.push_back (std::make_unique<juce::AudioProcessorValueTreeState::ComboBoxAttachment> (
            processor.apvts, paramID, *combo));
        cell.control = combo;
    }
    else if (dynamic_cast<juce::AudioParameterBool*> (param) != nullptr)
    {
        auto* toggle = toggles.add (new juce::ToggleButton());
        toggle->setComponentID (paramID);
        toggle->setTooltip (tooltip);
        toggle->setButtonText (UiControlSpec::shortName (paramID));
        parent.addAndMakeVisible (*toggle);
        buttonAttachments.push_back (std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (
            processor.apvts, paramID, *toggle));
        cell.control = toggle;
    }
    else
    {
        auto* slider = sliders.add (new juce::Slider());
        slider->setComponentID (paramID);
        slider->setTooltip (tooltip);
        slider->setSliderStyle (juce::Slider::RotaryVerticalDrag);
        slider->setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
        slider->setPopupDisplayEnabled (false, false, nullptr);

        // Normal accents are magenta, the small/niche tier is white,
        // and the heroes are a white disc + black marker + magenta arc (no
        // ring). `arcFrom` is the meaningful floor, `noArc` removes Seed's arc.
        const bool isSmall = cell.tier == Tier::small;
        const bool isHero  = cell.tier == Tier::hero;
        slider->setColour (juce::Slider::rotarySliderFillColourId,
                           isSmall ? UiTheme::accentWhite : UiTheme::accent);
        slider->getProperties().set ("accent", isSmall ? "white" : "magenta");
        slider->getProperties().set ("tier", UiControlSpec::tierName (cell.tier));
        slider->getProperties().set ("arcFrom", UiControlSpec::arcFrom (paramID));
        if (! UiControlSpec::hasArc (paramID))
            slider->getProperties().set ("noArc", true);
        if (isHero)
            slider->getProperties().set ("heroStyle", true);

        parent.addAndMakeVisible (*slider);
        sliderAttachments.push_back (std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment> (
            processor.apvts, paramID, *slider));
        cell.control = slider;

        cell.value = valueLabels.add (new juce::Label());
        cell.value->setFont (juce::Font (juce::FontOptions (10.0f)));
        cell.value->setMinimumHorizontalScale (0.82f);
        cell.value->setColour (juce::Label::textColourId, isSmall ? UiTheme::accentWhite : UiTheme::accent);
        cell.value->setJustificationType (juce::Justification::centred);
        cell.value->setTooltip (tooltip);
        cell.value->setInterceptsMouseClicks (false, false);
        parent.addAndMakeVisible (*cell.value);
        valueBindings.push_back ({ paramID, cell.value, {} });
    }

    return cell;
}

void SpectralStretchEditor::updateValueReadouts()
{
    // Parameter-only: no engine lock. paint calls this so a freshly
    // painted frame is correct even before a display-timer tick. The text is
    // cached per binding, so a 60 Hz repaint costs ~40 string compares.
    for (auto& binding : valueBindings)
        if (binding.label != nullptr)
            if (auto* param = processor.apvts.getParameter (binding.id))
            {
                const auto text = param->getCurrentValueAsText();
                if (text != binding.lastText)
                {
                    binding.lastText = text;
                    binding.label->setText (text, juce::dontSendNotification);
                }
            }
}

void SpectralStretchEditor::updateStatusReadout()
{
    // The FFT/hop/latency getters take engineLock, so this stays on the 20 Hz
    // data phase (and the constructor), never on the 60 Hz paint path.
    const int fft = processor.getAppliedFFTSize();
    const int hop = processor.getEngineHop();
    const int lat = processor.getEngineLatencySamples();
    juce::String s;
    s << "FFT " << (fft > 0 ? juce::String (fft) : juce::String ("-"))
      << "   HOP " << (hop > 0 ? juce::String (hop) : juce::String ("-"))
      << "   LATENCY " << (lat > 0 ? juce::String (lat) : juce::String ("-"));
    if (s != lastStatusText)
    {
        lastStatusText = s;
        statusLabel.setText (s, juce::dontSendNotification);
    }
}

void SpectralStretchEditor::updateReadouts()
{
    updateValueReadouts();
    updateStatusReadout();
}

juce::String SpectralStretchEditor::getValueReadout (const juce::String& parameterID) const
{
    for (const auto& binding : valueBindings)
        if (binding.id == parameterID && binding.label != nullptr)
            return binding.label->getText();
    return {};
}

void SpectralStretchEditor::refreshReadouts()
{
    // Snapshot/tool seam: status line + value texts. Only the 20 Hz data phase and
    // this explicit call reach the engine-locking status getters; paint() does not.
    updateReadouts();
}

void SpectralStretchEditor::timerCallback()
{
    // 60 Hz display tick. The waveform's snapshot/envelope copy runs
    // at 20 Hz (every third tick); the spectrograph tap and content columns run
    // every tick. Both paint from cached data on the 60 Hz ticks.
    ++displayTickCount;
    if (++dataPhase >= 3)
    {
        dataPhase = 0;
        ++dataTickCount;
        waveform.sampleData();          // one snapshot copy + envelope rebuild
        updateReadouts();
    }
    // The spectrograph runs on every 60 Hz display tick: it drains the
    // engine's hop-rate partial tap and advances its fixed content-time column grid.
    // The waveform also remaps its cached snapshot at 60 Hz (cheap playhead
    // metadata only; the heavy snapshot copy stays on the 20 Hz data phase).
    spectrograph.onDisplayTick();
    waveform.onDisplayTick();
    waveform.repaint();
    spectrograph.repaint();
}

void SpectralStretchEditor::paint (juce::Graphics& g)
{
    // Keep the value readouts correct in a freshly painted frame, even
    // when no display-timer tick has run (headless snapshot, first paint after a
    // synchronous SliderAttachment move). Parameter-only: no engineLock here.
    updateValueReadouts();
    g.fillAll (UiTheme::bg);
}
