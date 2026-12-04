#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "UiControlSpec.h"
#include "UiGroupCard.h"
#include "UiLookAndFeel.h"
#include "UiSpectrograph.h"
#include "UiWaveform.h"

class SpectralStretchAudioProcessor;

// SpectralStretchEditor — fresh horizontal editor.
//
// Layout: the 800x450 editor is the minimum. The eight group cards live in ONE
// bounded, scroll-free dial zone anchored at the bottom-left. The zone is a
// fixed rectangle: its width and height are the natural size of the four card
// columns at the standard cell metrics, so the size is the same at every window
// resolution. The card widths use fixed combo/toggle cells and knob-bound
// slider columns (labels may condense), so a different host font cannot change
// the zone size; the width is also capped by the reserved spectrograph floor
// (13 % of the editor width plus headroom). The cards tile that rectangle with
// touching borders and equal inner spacing. The waveform sits above the zone
// and grows in height as the window grows; the full-height spectrograph on the
// right takes the extra width. The waveform floor is 64 px at 800x450. The left region is a header (name + live engine
// status), the waveform, then EIGHT visible group cards:
//
//   MOTION   Speed (hero), Release, Hold, Interpolation, Pluck, Highs
//   COMB     Comb Sweep, Comb Notches, Comb Rate
//   TONAL    Refractor (hero), Pitch, Grid
//   CLONE    Clone, Clone Shift, Clone Spread
//   BLUR     Blur (hero), Blur Width, Blur Tension
//   ENGINE   Enabled, Bank Size, FFT Size, Mix, Free Run, Hop Size, Seed, Gain
//   AMPLITUDE Cutoff (hero), Balance, Spectral Tilt, Sine Limiter
//   TEXTURE  Formant, Residual, Phase Decorrelation
//
// The cards keep their four columns (left -> right):
//   [MOTION, COMB] [TONAL, TEXTURE] [BLUR, ENGINE] [AMPLITUDE, CLONE]
// so each control sits inside exactly one labelled card and every column
// starts with a hero card. Every APVTS parameter has exactly one bound control;
// each control's component ID is its parameter ID. The spectrograph and
// waveform carry the stable IDs "spectrograph"/"waveform"; the zone has ID
// "dial_zone".
//
// Tiers: hero / large / small, standard diameters 96 / 62 / 48 px
// (small = hero / 2 exactly). The small tier is the hard 48 px minimum. Normal
// accents are magenta; the small tier is white; heroes are a white disc with a
// black marker and a magenta arc starting at the meaningful floor.
// Headless-safe: nothing here creates a ComponentPeer.
class SpectralStretchEditor : public juce::AudioProcessorEditor,
                             private juce::Timer
{
public:
    explicit SpectralStretchEditor (SpectralStretchAudioProcessor&);
    ~SpectralStretchEditor() override;

    void paint (juce::Graphics&) override;
    void resized() override;

    // Display tick architecture, exposed for the objective gates:
    // ONE editor timer at 60 Hz drives both displays. The expensive engine data
    // sampling (waveform snapshot / spectrum view) runs every third tick (20 Hz);
    // the other two ticks only repaint the cached views.
    static constexpr int kDisplayTickHz = 60;
    static constexpr int kDataTickHz = 20;
    int getDisplayTickHz() const noexcept          { return kDisplayTickHz; }
    int getDisplayTimerIntervalMs() const noexcept { return getTimerInterval(); }
    long long getDisplayTickCount() const noexcept { return displayTickCount; }
    long long getDataTickCount() const noexcept    { return dataTickCount; }

    // The string actually painted in a slider parameter's value label.
    // paint() refreshes the readouts, so this is correct even in a headless paint
    // with no display-timer tick (the snapshot/README path).
    juce::String getValueReadout (const juce::String& parameterID) const;

    // Status + value readouts, including the engine-locking
    // FFT/HOP/LATENCY line. The snapshot harness calls this after prepareToPlay and
    // before rendering; paint() stays parameter-only, so it never takes engineLock.
    void refreshReadouts();

private:
    using Tier = UiControlSpec::Tier;

    struct Cell
    {
        juce::String id;                      // parameter ID (label relabelling)
        juce::Component* control = nullptr;   // slider / combo / toggle (owned by the editor)
        juce::Label* name = nullptr;          // owned by nameLabels
        juce::Label* value = nullptr;         // owned by valueLabels (sliders only)
        Tier tier = Tier::small;
    };

    // One control column inside a group card (cells stacked vertically).
    using CellColumn = std::vector<Cell>;

    struct Group
    {
        UiGroupCard* card = nullptr;          // owned by groupCards
        std::vector<CellColumn> columns;      // left -> right
    };

    void buildLayout();
    void prepareCellMetrics();          // standard text/tier metrics
    void layoutDialZone();              // reflow from the live zone bounds
    Cell buildControl (const juce::String& paramID, juce::Component& parent);
    void layoutCell (Cell&, juce::Rectangle<int>);
    void layoutGroup (Group&, juce::Rectangle<int> cardBounds, bool topAlign);

    int nameHeight() const;
    int valueHeight() const;
    int headerHeight() const;
    int comboTallHeight() const;
    int cellHeightFor (const Cell&) const;
    int cellWidthFor (const Cell&) const;
    int cellInsetLeft (const Cell&, int columnWidth) const;
    int cellInsetRight (const Cell&, int columnWidth) const;
    int columnWidth (const CellColumn&) const;
    int columnInsetLeft (const CellColumn&, int columnWidth) const;
    int columnInsetRight (const CellColumn&, int columnWidth) const;
    int groupPadLeft (const Group&) const;
    int groupPadRight (const Group&) const;
    int groupColumnGap (const Group&) const;
    int columnMinWidth (const CellColumn&) const;
    int columnContentHeight (const CellColumn&) const;
    int groupContentWidth (const Group&) const;
    int groupContentHeight (const Group&) const;
    int groupCardWidth (const Group&) const;
    int groupCardHeight (const Group&) const;
    int dialZoneNaturalWidth() const;
    int dialZoneNaturalHeight() const;

    // Split so paint can refresh the parameter value labels without
    // taking the engine lock; the header status line stays on the 20 Hz data phase.
    void updateValueReadouts();
    void updateStatusReadout();
    void updateReadouts();
    void timerCallback() override;

    int knobSizeFor (Tier) const;   // tier diameter at the current knobScale

    SpectralStretchAudioProcessor& processor;
    UiLookAndFeel lookAndFeel;

    juce::Label titleLabel;
    juce::Label statusLabel;

    juce::Component dialZone;        // bounded control region (ID "dial_zone")
    UiWaveform waveform;
    UiSpectrograph spectrograph;
    // Owned hover tooltips: the editor creates the window so the host does
    // not need to provide one, and it uses the editor's LookAndFeel (which
    // wraps a tip at kTooltipMaxWidth instead of the JUCE default 400 px).
    juce::TooltipWindow tooltipWindow;

    std::vector<Group> groups;      // in column order: motion, texture, comb, tonal, ...
    juce::OwnedArray<UiGroupCard> groupCards;

    juce::OwnedArray<juce::Label> nameLabels;
    juce::OwnedArray<juce::Label> valueLabels;
    juce::OwnedArray<juce::Slider> sliders;
    juce::OwnedArray<juce::ComboBox> combos;
    juce::OwnedArray<juce::ToggleButton> toggles;

    // Cache the last painted text so a 60 Hz/repaint-time refresh does
    // not rebuild or reset ~40 label strings.
    struct ValueBinding
    {
        juce::String id;
        juce::Label* label = nullptr;
        juce::String lastText;
    };
    std::vector<ValueBinding> valueBindings;
    juce::String lastStatusText;

    // Declared after the controls so they are destroyed first.
    std::vector<std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment>> sliderAttachments;
    std::vector<std::unique_ptr<juce::AudioProcessorValueTreeState::ComboBoxAttachment>> comboAttachments;
    std::vector<std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment>> buttonAttachments;

    juce::Rectangle<int> controlsArea;
    float knobScale = 1.0f;   // 0 = the standard tier sizes

    // 60 Hz display tick, data sampling every third tick (20 Hz).
    long long displayTickCount = 0;
    long long dataTickCount = 0;
    int dataPhase = 2;        // first tick samples immediately

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (SpectralStretchEditor)
};
