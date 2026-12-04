#include "UiWaveform.h"
#include "PluginProcessor.h"
#include "UiLookAndFeel.h"

#include <algorithm>
#include <cmath>

namespace
{
    // Display-only text metric. The deprecated Font::getStringWidth (JUCE 8
    // points at the text layout classes) is deliberately kept for the pill
    // sizing: it is the same simple metric the card layout uses, and the size
    // is only a display bound. The deprecation warning is scoped like the
    // existing layout helper's.
    int warningTextWidth (const juce::Font& font, const juce::String& text)
    {
#if defined (__GNUC__)
   #pragma GCC diagnostic push
   #pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#elif defined (_MSC_VER)
   #pragma warning (push)
   #pragma warning (disable: 4996)
#endif
        return juce::roundToInt (font.getStringWidth (text));
#if defined (__GNUC__)
   #pragma GCC diagnostic pop
#elif defined (_MSC_VER)
   #pragma warning (pop)
#endif
    }
}


//==============================================================================
juce::Colour UiWaveform::inputColour() { return UiTheme::accent; }
juce::Colour UiWaveform::wetColour()   { return juce::Colour (0xff38b8ff); }

juce::Colour UiWaveform::overlapColour()
{
    // The user-chosen single blend mode: Difference. The overlap is the
    // per-channel absolute difference of the two source colours (a derived colour,
    // not an arbitrary 50/50 mix), so the A and B layers genuinely blend.
    const auto a = inputColour();
    const auto b = wetColour();
    const auto diff = [] (juce::uint8 x, juce::uint8 y)
    {
        return (juce::uint8) (x > y ? x - y : y - x);
    };
    return juce::Colour::fromRGB (diff (a.getRed(), b.getRed()),
                                  diff (a.getGreen(), b.getGreen()),
                                  diff (a.getBlue(), b.getBlue()));
}

juce::Colour UiWaveform::getPlayheadColour() const noexcept
{
    // Always white: the old coverage-weighted black-on-bright
    // contrast decision was removed (the trace has no white fill).
    return juce::Colours::white;
}

int UiWaveform::measureWarningTextWidth (const juce::String& text) const
{
    return warningTextWidth (juce::Font { juce::FontOptions (kWarningFontHeight) }, text);
}

UiWaveform::UiWaveform (SpectralStretchAudioProcessor& p)
    : proc (p)
{
    setComponentID ("waveform");
    setOpaque (true);

    followButton.setComponentID ("followPlayhead");
    followButton.setButtonText ("FOLLOW");
    followButton.setTooltip ("Toggle the live Follow window centred on the playhead.");
    followButton.onClick = [this]
    {
        followPlayhead = ! followPlayhead;
        refresh();          // immediate re-map; no wait for the data tick
        repaint();
    };
    addAndMakeVisible (followButton);

    wetButton.setComponentID ("showWet");
    wetButton.setButtonText ("A/B WET");
    wetButton.setTooltip ("Overlay the wet output (B) on the input history (A).");
    wetButton.onClick = [this]
    {
        showWet = ! showWet;
        updateLegend();
        repaint();
    };
    addAndMakeVisible (wetButton);

    // Momentary Reset Playhead control: a TextButton that toggles the automatable
    // bool parameter, and the processor seeks on each 0.5 crossing (both edges), so
    // every press is one seek and automation can drive it too.
    resetButton.setComponentID ("resetPlayhead");
    resetButton.setButtonText ("RESET");
    resetButton.setTooltip ("Reset the playhead to the latest input position (automate: a 0.5 crossing triggers).");
    resetButton.setClickingTogglesState (true);
    addAndMakeVisible (resetButton);
    resetAttachment = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (
        proc.apvts, "resetPlayhead", resetButton);

    // The legend is real components so the contract can read the
    // A / B / overlap entries and their colours (the drawn overlap swatch is
    // the Difference blend, not either pure colour).
    const juce::String ids[] = { "legendA", "legendB", "legendAB" };
    const juce::String texts[] = { "A INPUT", "B WET", "A+B" };
    juce::Label* labels[] = { &legendA, &legendB, &legendMix };
    for (int i = 0; i < 3; ++i)
    {
        labels[i]->setComponentID (ids[i]);
        labels[i]->setText (texts[i], juce::dontSendNotification);
        labels[i]->setFont (juce::Font (juce::FontOptions (9.5f)));
        labels[i]->setJustificationType (juce::Justification::centredLeft);
        labels[i]->setInterceptsMouseClicks (false, false);
        addAndMakeVisible (*labels[i]);
    }
    legendA.setColour (juce::Label::textColourId, inputColour());
    legendB.setColour (juce::Label::textColourId, wetColour());
    legendMix.setColour (juce::Label::textColourId, overlapColour());
    updateLegend();

    // No per-component timer: the editor's 60 Hz display tick calls
    // sampleData() at 20 Hz and repaints this view at 60 Hz.
}

UiWaveform::~UiWaveform() = default;

void UiWaveform::updateLegend()
{
    legendB.setVisible (showWet);
    legendMix.setVisible (showWet);
}

juce::Rectangle<int> UiWaveform::calculatePlotBounds() const
{
    auto r = getLocalBounds().reduced (6, 3);
    r.removeFromTop (18);      // header: legend + Follow / A-B buttons
    r.removeFromBottom (14);   // footer: time readout / mode
    return r;
}

void UiWaveform::resized()
{
    auto header = getLocalBounds().reduced (6, 3).removeFromTop (18);
    resetButton.setBounds (header.removeFromRight (58));
    header.removeFromRight (4);
    wetButton.setBounds (header.removeFromRight (70));
    header.removeFromRight (4);
    followButton.setBounds (header.removeFromRight (70));
    header.removeFromRight (4);
    legendA.setBounds (header.removeFromLeft (48));
    legendB.setBounds (header.removeFromLeft (44));
    legendMix.setBounds (header.removeFromLeft (34));
    plotBounds = calculatePlotBounds();
    repaint();
}

void UiWaveform::sampleData()
{
    // The 20 Hz DATA tick (called by the editor's 60 Hz timer): one
    // snapshot copy + envelope rebuild.
    refresh();
}

void UiWaveform::onDisplayTick()
{
    // A prepare or a committed FFT/hop change bumps the processor's reset epoch.
    // Refresh on the very next display frame so the large WARMING UP pill
    // appears immediately instead of waiting for the 20 Hz data sample.
    if (proc.getUiResetEpoch() != lastResetEpoch)
    {
        refresh();
        return;
    }

    // 60 Hz live Follow window: one processor lock reads readPos AND copies
    // the mono history centred on that same readPos, so A is present every frame and
    // the trace matches the playhead. The span follows the live playhead motion.
    if (snap.sampleRate <= 0.0 || plotBounds.getWidth() <= 0)
        return;
    const ss::FollowWindowInfo fw = proc.getFollowWindow (liveFollowMono, &liveFollowWet);
    playReadPos = fw.readPos;
    playWriteCount = fw.writeCount;
    playEffSpeed = fw.effSpeed;
    followSamples = fw.samples;
    liveFollowStart = fw.start;
    updateModeText();
    computeColumns();
}

// Non-follow cursor / audible locate. `hoverAt` is display only; `clickAt`
// seeks only in FREE RUN and otherwise shows a transient footer warning.
void UiWaveform::mouseMove (const juce::MouseEvent& e)
{
    hoverAt (e.x);
}

void UiWaveform::mouseExit (const juce::MouseEvent&)
{
    if (hoverX >= 0)
    {
        hoverX = -1;
        repaint();
    }
}

void UiWaveform::mouseDown (const juce::MouseEvent& e)
{
    if (e.mods.isLeftButtonDown())
        clickAt (e.x);
}

void UiWaveform::hoverAt (int componentX)
{
    const int next = (! followPlayhead
                      && componentX >= plotBounds.getX()
                      && componentX < plotBounds.getRight()) ? componentX : -1;
    if (next != hoverX)
    {
        hoverX = next;
        repaint();
    }
}

int64_t UiWaveform::getSampleAtX (int componentX) const
{
    const int w = juce::jmax (1, mapWidth > 0 ? mapWidth : plotBounds.getWidth());
    const int x = juce::jlimit (0, w - 1, componentX - plotBounds.getX());
    const double pos = mapStart + mapSpan * (double) x / (double) juce::jmax (1, w - 1);
    return (int64_t) std::llround (pos);
}

void UiWaveform::clickAt (int componentX)
{
    if (followPlayhead || componentX < plotBounds.getX() || componentX >= plotBounds.getRight())
        return;

    if (! proc.isFreeRunning())
    {
        setSeekWarning ("Seeking is only available in FREE RUN");
        return;
    }

    if (proc.requestSeekToSample (getSampleAtX (componentX)))
    {
        seekWarning.clear();
        hoverX = componentX;
        repaint();
    }
    else
    {
        setSeekWarning ("Seeking is only available in FREE RUN");
    }
}

void UiWaveform::setSeekWarning (const juce::String& text)
{
    seekWarning = text;
    seekWarningUntilMs = juce::Time::getMillisecondCounterHiRes() + 2500.0;
    repaint();
}

bool UiWaveform::isSeekWarningVisible() const noexcept
{
    return seekWarning.isNotEmpty()
        && juce::Time::getMillisecondCounterHiRes() < seekWarningUntilMs;
}

//==============================================================================
void UiWaveform::refresh()
{
    snap = proc.getWaveformSnapshot();
    ++dataSamples;
    ++envelopeComputes;   // one rebuild per 20 Hz data change

    // The live copy is refreshed here too so a headless paint (no 60 Hz
    // tick) still renders a current frame centred on the playhead it draws.
    const ss::FollowWindowInfo fw = proc.getFollowWindow (liveFollowMono, &liveFollowWet);
    playReadPos = fw.readPos;
    playWriteCount = fw.writeCount;
    playEffSpeed = fw.effSpeed;
    followSamples = fw.samples;
    liveFollowStart = fw.start;

    const int64_t written = juce::jmax<int64_t> (0, snap.writeCount);
    capacitySamples = snap.lagMax > 0.0
                    ? (int64_t) std::ceil (snap.lagMax)
                    : 0;
    usedSamples = capacitySamples > 0 ? juce::jmin (written, capacitySamples) : written;

    // The engine horizon is the 30 s capacity: short history => warming. A
    // history-preserving reset (FFT/hop change) also holds a short post-reset
    // window, so the change is visible even though the trace is kept.
    warmUntilWrite = snap.warmUntilWrite;
    warming = (capacitySamples > 0 && usedSamples < capacitySamples)
           || (warmUntilWrite > 0 && written < warmUntilWrite);
    lastResetEpoch = snap.resetEpoch;

    // Playhead position INSIDE the buffer relative to the
    // capacity, clamped to [0, capacity] — not a growing absolute time.
    const double fs = snap.sampleRate > 0.0 ? snap.sampleRate : 48000.0;
    capacitySeconds = (double) capacitySamples / fs;
    if (capacitySamples > 0)
    {
        const int64_t bufferStart = juce::jmax<int64_t> (0, written - capacitySamples);
        const double posIn = (snap.readPos - (double) bufferStart) / fs;
        playheadSeconds = juce::jlimit (0.0, capacitySeconds, posIn);
    }
    else
    {
        playheadSeconds = 0.0;
    }

    timeText = "t " + juce::String (playheadSeconds, 2) + " s / "
             + juce::String (capacitySeconds, 2) + " s";
    updateModeText();

    computeColumns();

    // Remember what this cache represents: the cheap revision and the
    // geometry the column arrays were built for.
    lastDataRevision = proc.getUiDataRevision();
    lastComputeWidth = plotBounds.getWidth();
    lastComputeHeight = plotBounds.getHeight();
}

void UiWaveform::updateModeText()
{
    if (! followPlayhead)
    {
        modeText.clear();   // the time readout alone identifies the whole-buffer view
        return;
    }
    const double fs = snap.sampleRate > 0.0 ? snap.sampleRate : 48000.0;
    const int ms = juce::jmax (1, juce::roundToInt (1000.0 * (double) followSamples / fs));
    modeText = "FOLLOW " + juce::String (ms) + " ms";
}

void UiWaveform::refreshIfNeededForPaint()
{
    // paint is cheap: on screen (a peer exists) it never copies or
    // rebuilds; the 20 Hz data tick owns that, except for a geometry change,
    // which must resize the column arrays. A headless paint (the GUI tests) has
    // no peer, so it refreshes only when the processor's cheap revision
    // changed — an unchanged snapshot/repaint performs no work at all, which
    // the envelope-compute counter gates.
    const int w = plotBounds.getWidth();
    const int h = plotBounds.getHeight();
    const bool geometryChanged = w != lastComputeWidth || h != lastComputeHeight;
    const bool neverComputed = lastComputeWidth < 0 || lastComputeHeight < 0;
    const bool headless = getPeer() == nullptr;
    if (headless)
    {
        if (proc.getUiDataRevision() != lastDataRevision
            || proc.getUiResetEpoch() != lastResetEpoch)
            refresh();
        else if (geometryChanged || neverComputed)
        {
            // A resize only remaps the existing snapshot; do not copy the
            // whole history again. The 20 Hz data tick still owns the snapshot copy.
            if (! snap.inMin.empty())
            {
                computeColumns();
                lastComputeWidth = w;
                lastComputeHeight = h;
            }
            else
                refresh();
        }
    }
    else if (geometryChanged || neverComputed)
    {
        if (snap.sampleRate > 0.0)
        {
            computeColumns();
            lastComputeWidth = w;
            lastComputeHeight = h;
        }
        else
            refresh();
    }
}

//==============================================================================
void UiWaveform::paint (juce::Graphics& g)
{
    plotBounds = calculatePlotBounds();
    refreshIfNeededForPaint();

    const auto r = getLocalBounds();
    g.setColour (UiTheme::panel);
    g.fillRect (r);
    g.setColour (UiTheme::line);
    g.drawRect (r, 1);

    const auto plot = plotBounds;
    if (plot.getWidth() <= 1 || plot.getHeight() <= 1)
    {
        warmingPillBounds = {};
        seekPillBounds = {};
        return;
    }

    // Zero line + light horizontal grid.
    g.setColour (UiTheme::line);
    g.drawHorizontalLine ((int) plot.getCentreY(), (float) plot.getX(), (float) plot.getRight());
    for (int i = 1; i < 4; ++i)
    {
        const float y = (float) plot.getY() + (float) plot.getHeight() * (float) i / 4.0f;
        g.setColour (UiTheme::line.withAlpha (0.35f));
        g.drawHorizontalLine ((int) y, (float) plot.getX(), (float) plot.getRight());
    }

    drawWarningBackgrounds (g);
    drawEnvelopes (g);

    // Hover ghost: a dim vertical line under the white playhead, non-follow only.
    if (! followPlayhead && hoverX >= plot.getX() && hoverX < plot.getRight())
    {
        g.setColour (UiTheme::muted.withAlpha (0.55f));
        g.drawVerticalLine (hoverX, (float) plot.getY(), (float) plot.getBottom());
    }

    // Playhead: always white, on both a quiet trace and a bright fill.
    g.setColour (getPlayheadColour());
    g.drawVerticalLine (juce::jlimit (plot.getX(), plot.getRight() - 1, playheadX),
                        (float) plot.getY(), (float) plot.getBottom());

    drawTextRows (g);
}

void UiWaveform::drawTextRows (juce::Graphics& g)
{
    drawWarningText (g, "WARMING UP", warmingPillBounds);
    if (! seekPillBounds.isEmpty())
        drawWarningText (g, seekWarning, seekPillBounds);

    auto footer = getLocalBounds().reduced (6, 3).removeFromBottom (14);
    g.setFont (juce::Font (juce::FontOptions (9.5f)));
    g.setColour (UiTheme::muted);
    if (modeText.isNotEmpty())
        g.drawText (modeText, footer, juce::Justification::centredLeft, false);
    g.drawText (timeText, footer, juce::Justification::centredRight, false);
}

juce::Rectangle<int> UiWaveform::warningPillRect (const juce::String& text, bool upper) const
{
    if (text.isEmpty() || plotBounds.getWidth() < 24 || plotBounds.getHeight() < 8)
        return {};

    const juce::Font font { juce::FontOptions (kWarningFontHeight) };
    const int padX = juce::roundToInt (kWarningPillPadX);
    const int padY = juce::roundToInt (kWarningPillPadY);
    const int textW = warningTextWidth (font, text);
    const int pillW = juce::jmin (juce::jmax (1, plotBounds.getWidth() - 4), textW + 2 * padX);
    const int pillH = juce::jmin (juce::jmax (1, plotBounds.getHeight() - 2),
                                  juce::roundToInt (kWarningFontHeight) + 2 * padY);
    const int x = plotBounds.getCentreX() - pillW / 2;
    const int y = upper ? plotBounds.getY() + 1
                        : plotBounds.getBottom() - 1 - pillH;
    return { x, y, pillW, pillH };
}

void UiWaveform::drawWarningBackgrounds (juce::Graphics& g)
{
    warmingPillBounds = {};
    seekPillBounds = {};

    // Large warnings live over the plot: warming upper-centre, the transient
    // seek warning lower-centre. The backing is drawn below the envelopes so
    // the trace is never hidden; the text goes on top. On a plot too short for
    // two pills the transient seek warning wins and warming waits (its state
    // is still true).
    const bool seekVisible = isSeekWarningVisible();
    const int pillH = juce::jmin (juce::jmax (0, plotBounds.getHeight() - 2),
                                  juce::roundToInt (kWarningFontHeight
                                                    + 2.0f * kWarningPillPadY));
    const bool bothFit = pillH > 0 && plotBounds.getHeight() >= 2 * pillH + 2;
    if (warming && (! seekVisible || bothFit))
    {
        warmingPillBounds = warningPillRect ("WARMING UP", true);
        if (! warmingPillBounds.isEmpty())
        {
            g.setColour (juce::Colours::black.withAlpha (0.62f));
            g.fillRoundedRectangle (warmingPillBounds.toFloat(), 5.0f);
        }
    }
    if (seekVisible)
    {
        seekPillBounds = warningPillRect (seekWarning, false);
        if (! seekPillBounds.isEmpty())
        {
            g.setColour (juce::Colours::black.withAlpha (0.62f));
            g.fillRoundedRectangle (seekPillBounds.toFloat(), 5.0f);
        }
    }
}

void UiWaveform::drawWarningText (juce::Graphics& g, const juce::String& text,
                                  const juce::Rectangle<int>& pill) const
{
    if (text.isEmpty() || pill.isEmpty())
        return;

    const int padX = juce::roundToInt (kWarningPillPadX);
    g.setColour (juce::Colours::white.withAlpha (0.20f));
    g.drawRoundedRectangle (pill.toFloat().reduced (0.5f), 5.0f, 1.0f);
    g.setColour (juce::Colours::white.withAlpha (0.95f));
    g.setFont (juce::Font { juce::FontOptions (kWarningFontHeight) });
    g.drawText (text, pill.reduced (padX, 0), juce::Justification::centred, false);
}

//==============================================================================
bool UiWaveform::columnHasA (int x) const noexcept
{
    return x >= 0 && (size_t) x < columnA.size() && columnA[(size_t) x] != 0;
}

bool UiWaveform::columnHasB (int x) const noexcept
{
    return x >= 0 && (size_t) x < columnB.size() && columnB[(size_t) x] != 0;
}

uint8_t UiWaveform::columnKind (int x) const noexcept
{
    return x >= 0 && (size_t) x < kind.size() ? kind[(size_t) x] : (uint8_t) 0;
}

juce::Colour UiWaveform::columnAColour (int x) const noexcept
{
    if (! columnHasA (x))
        return juce::Colours::transparentBlack;
    return inputColour();
}

juce::Colour UiWaveform::columnBColour (int x) const noexcept
{
    if (! columnHasB (x))
        return juce::Colours::transparentBlack;
    return wetColour();
}

juce::Colour UiWaveform::columnBlendColour (int x) const noexcept
{
    if (columnKind (x) != 3)
        return juce::Colours::transparentBlack;
    return overlapColour();
}

bool UiWaveform::getColumnEnvelope (int x, bool wet, float& lo, float& hi) const noexcept
{
    if (x < 0 || (size_t) x >= aLo.size())
        return false;
    const bool has = wet ? columnHasB (x) : columnHasA (x);
    if (! has)
        return false;
    lo = wet ? bLo[(size_t) x] : aLo[(size_t) x];
    hi = wet ? bHi[(size_t) x] : aHi[(size_t) x];
    return true;
}

float UiWaveform::getColumnTopY (int x) const noexcept
{
    if (x < 0 || (size_t) x >= topY.size() || columnKind (x) == 0)
        return -1.0f;
    return topY[(size_t) x];
}

float UiWaveform::getColumnBottomY (int x) const noexcept
{
    if (x < 0 || (size_t) x >= botY.size() || columnKind (x) == 0)
        return -1.0f;
    return botY[(size_t) x];
}
