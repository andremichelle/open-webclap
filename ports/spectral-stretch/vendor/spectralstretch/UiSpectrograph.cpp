#include "UiSpectrograph.h"
#include "PluginProcessor.h"
#include "UiLookAndFeel.h"
#include "UiSpectroTrace.h"

#include <cmath>

// Control/host half of UiSpectrograph: constructor and child controls,
// resized layout, the 60 Hz display tick, the display-only nudge buttons/labels,
// the 60 Hz paint and the read-only test getters. The trail data lives in
// UiSpectroTrail.cpp and the per-column trace drawing in UiSpectroTrailDraw.cpp;
// the class, its component IDs and the renderer are unchanged.

using namespace ui_spectro;

namespace
{
    constexpr float kTiltStep = 3.0f;     // dB/oct per button click
    constexpr float kTiltLimit = 12.0f;
}

UiSpectrograph::UiSpectrograph (SpectralStretchAudioProcessor& p)
    : proc (p)
{
    setComponentID ("spectrograph");
    setOpaque (true);
    // What the trace means: this is the one place the display explains the
    // partial model, so it is kept short enough for the tooltip window to
    // wrap fully.
    setTooltip ("A sine partial is one tracked sinusoid: frequency, amplitude and phase "
                "measured every hop. One line per partial; frequency vertical, level "
                "brightness, time horizontal; blur/clone ghosts are synthesised.");

    tiltDown.setComponentID ("displayTiltDown");
    tiltDown.setButtonText ("-");
    tiltDown.setTooltip ("Display tilt down (3 dB/oct); display only, no audio change.");
    tiltDown.onClick = [this] { nudgeTilt (-kTiltStep); };
    addAndMakeVisible (tiltDown);

    tiltUp.setComponentID ("displayTiltUp");
    tiltUp.setButtonText ("+");
    tiltUp.setTooltip ("Display tilt up (3 dB/oct); display only, no audio change.");
    tiltUp.onClick = [this] { nudgeTilt (kTiltStep); };
    addAndMakeVisible (tiltUp);

    tiltLabel.setComponentID ("displayTilt");
    tiltLabel.setJustificationType (juce::Justification::centredRight);
    tiltLabel.setFont (juce::Font (juce::FontOptions (9.5f)));
    tiltLabel.setColour (juce::Label::textColourId, UiTheme::muted);
    tiltLabel.setTooltip ("Spectrogram display tilt in dB per octave (display only).");
    tiltLabel.setInterceptsMouseClicks (false, false);
    addAndMakeVisible (tiltLabel);
    updateTiltLabel();

    axisDown.setComponentID ("displayAxisDown");
    axisDown.setButtonText ("-");
    axisDown.setTooltip ("Frequency axis toward LOG (display only, no audio change).");
    axisDown.onClick = [this] { nudgeAxis (-kAxisStep); };
    addAndMakeVisible (axisDown);

    axisUp.setComponentID ("displayAxisUp");
    axisUp.setButtonText ("+");
    axisUp.setTooltip ("Frequency axis toward LINEAR (display only, no audio change).");
    axisUp.onClick = [this] { nudgeAxis (kAxisStep); };
    addAndMakeVisible (axisUp);

    axisLabel.setComponentID ("displayAxis");
    axisLabel.setJustificationType (juce::Justification::centredRight);
    axisLabel.setFont (juce::Font (juce::FontOptions (9.5f)));
    axisLabel.setColour (juce::Label::textColourId, UiTheme::muted);
    axisLabel.setTooltip ("Frequency axis blend: LOG at 0%, LINEAR at 100% (display only).");
    axisLabel.setInterceptsMouseClicks (false, false);
    addAndMakeVisible (axisLabel);
    updateAxisLabel();

    speedDown.setComponentID ("displaySpeedDown");
    speedDown.setButtonText ("-");
    speedDown.setTooltip ("Slower scroll (0.25x / 2x / 10x); display only, no audio change.");
    speedDown.onClick = [this] { nudgeSpeed (-1); };
    addAndMakeVisible (speedDown);

    speedUp.setComponentID ("displaySpeedUp");
    speedUp.setButtonText ("+");
    speedUp.setTooltip ("Faster scroll (0.25x / 2x / 10x); display only, no audio change.");
    speedUp.onClick = [this] { nudgeSpeed (1); };
    addAndMakeVisible (speedUp);

    speedLabel.setComponentID ("displaySpeed");
    speedLabel.setJustificationType (juce::Justification::centredRight);
    speedLabel.setFont (juce::Font (juce::FontOptions (9.5f)));
    speedLabel.setColour (juce::Label::textColourId, UiTheme::muted);
    speedLabel.setTooltip ("Spectrogram scroll speed: 0.25x / 2x / 10x (display only).");
    speedLabel.setInterceptsMouseClicks (false, false);
    addAndMakeVisible (speedLabel);
    updateSpeedLabel();

    // No per-component timer: the editor's 60 Hz tick calls onDisplayTick
    // and repaints this view; the tap drain and column advance are 60 Hz too.
}

UiSpectrograph::~UiSpectrograph() = default;

juce::Rectangle<int> UiSpectrograph::calculatePlotBounds() const
{
    auto r = getLocalBounds().reduced (2, 2);
    r.removeFromTop (3 * 15 + 2);   // TILT / BIAS / SPEED rows
    return r;
}

void UiSpectrograph::resized()
{
    auto rows = getLocalBounds().reduced (3, 2);
    auto layoutRow = [&] (juce::TextButton& minus, juce::Label& label, juce::TextButton& plus)
    {
        auto row = rows.removeFromTop (15);
        plus.setBounds (row.removeFromRight (16));
        minus.setBounds (row.removeFromRight (16));
        row.removeFromRight (2);
        label.setBounds (row);
    };
    layoutRow (tiltDown, tiltLabel, tiltUp);
    layoutRow (axisDown, axisLabel, axisUp);
    layoutRow (speedDown, speedLabel, speedUp);

    plotBounds = calculatePlotBounds();
    ensureTrail();
    repaint();
}

void UiSpectrograph::onDisplayTick()
{
    // Called by the editor's 60 Hz timer every tick. The spectrograph
    // advances its fixed content-time column grid by 1/60 s; the engine's hop-rate
    // partial tap supplies the data, so the 10x trace is not a duplicated 20 Hz stamp.
    advanceTrail (1.0 / 60.0);

    // A display change re-renders the stored history with a fixed
    // per-tick budget so no message-thread call blocks: the rightmost (newest)
    // columns get the new state first and the rest keep the old image.
    if (trailDirty)
    {
        if (usesSlicedRerender())
            slicePendingRerender (kRerenderBudgetMs);
        else
            rerenderHistory();
    }
}

void UiSpectrograph::advanceTrail (double dtSeconds)
{
    syntheticHead = false;
    ensureTrail();

    // Drain only the new hop-rate frames every tick; the copy is small (the engine
    // publishes at ~250 Hz and the audio thread holds the same lock while writing).
    bool seekEpoch = false;
    const bool epochChanged = proc.collectPartialFrames (frameScratch, &seekEpoch);
    if (epochChanged)
    {
        if (! seekEpoch)
        {
            // Prepare / FFT change restarts the engine. Drop the stored traces so a
            // reused identity can never bridge across the change.
            if (trailValid && trailW > 0)
            {
                history.assign ((size_t) trailW, DisplayColumn {});
                juce::Graphics g (trail);
                g.fillAll (trailBase());
            }
            recentFrames.clear();
            lastColumnTime = 0.0;
            lastContentTime = 0.0;
            haveNewestFrame = false;
            newestFrameTime = 0.0;
            lastRateSign = 0;
            trailValid = false;
            seekResyncPending = false;
            trailDirty = false;
            rerenderNext = -1;
            haveTapTime = false;
            lastTapTime = 0.0;
            tapStallSeconds = 0.0;
            tapStalled = false;
        }
        else
        {
            // A seek KEEPS the trace: the user chose a time jump to read as a
            // break in the history, never as a wipe. The epoch bump only stops the reader
            // replaying pre-seek ring frames (collectPartialFrames moved the cursor to the
            // post-seek write); re-anchor the column grid on the first post-seek frame so
            // the new columns really are the new position's data.
            seekResyncPending = true;
        }
    }
    appendRecentFrames (frameScratch, seekResyncPending);

    // Refresh the playhead's content rate at the full 60 Hz from the cheap
    // metadata read (readPos / effSpeed only). The old code used lastView.effSpeed, which is
    // refreshed every third tick (20 Hz); that stale estimate made the uniform column grid
    // jitter (the small forward "kinks") and flipped direction a tick or two late at the
    // reverse speed change. The tap's own newest frame supplies the content time itself.
    // When the host transport is followed the tap is stamped with the host time, so the
    // columns advance in host seconds (1 s per wall second) regardless of Speed; free-run
    // keeps the content-time rate (the playhead's real advance).
    const bool followHost = proc.isTransportFollowing();
    if (followHost != transportFollowSeen)
    {
        // The tap just switched between content time and host time. Re-anchor the column
        // grid on the first frame in the new base so the two timelines do not leave a
        // permanent offset in the drawn history.
        if (trailValid)
            seekResyncPending = true;
        transportFollowSeen = followHost;
        // The next frame seeds the stall clock in the new time base; the old base's tap time
        // cannot be compared with it.
        haveTapTime = false;
        tapStallSeconds = 0.0;
        tapStalled = false;
    }
    contentRate = followHost ? 1.0 : proc.getPlaybackInfo().effSpeed;

    // Tap advance tracking. While the transport is followed the tap time is host time, a wall
    // clock: a tap that stops advancing means the transport stopped (a paused host with a
    // frozen clock, or no processBlock calls). That is the only base where the stall clock
    // runs: in free run the tap is analysis-content time, which legitimately stops at a
    // clamped playhead, and the display holds honestly there.
    const double tapPrev = lastTapTime;
    bool tapMoved = false;
    if (haveNewestFrame)
    {
        if (! haveTapTime)
        {
            haveTapTime = true;
            lastTapTime = newestFrameTime;   // the first frame seeds the clock, it is not a jump
        }
        else if (std::abs (newestFrameTime - lastTapTime) > 1.0e-9)
        {
            tapMoved = true;
            lastTapTime = newestFrameTime;
        }
    }
    tapStallSeconds = tapMoved ? 0.0 : tapStallSeconds + juce::jmax (0.0, dtSeconds);
    const bool wasTapStalled = tapStalled;
    tapStalled = followHost && tapStallSeconds >= kTapStallSeconds;
    const bool tapResumed = tapMoved && wasTapStalled;
    const double tapNow = haveNewestFrame ? newestFrameTime : lastTapTime;

    // The engine view is still needed for the sample rate / axis top / test seams, but
    // it is a full partial+noise copy: keep it at 20 Hz, not on every 60 Hz tick.
    if (lastView.sampleRate <= 0.0 || (++lastViewPhase % 3) == 0)
        lastView = proc.getEngineSpectrumView();

    syncTraceInterpolation();

    if (! trailValid)
    {
        fillTrail (lastView);
        return;
    }

    // A tap that moves AGAINST the direction of travel is a time discontinuity, not content
    // motion: a host clock that jumped back when the transport resumed from the paused
    // playhead, a locate/loop, or the content/host base switch. Left alone, the column grid
    // stayed ahead of the tap and the display stayed blank until the tap climbed back to it
    // (a pause of D seconds blanked the strip for D seconds). A grid further than
    // kMaxContentLag from a live tap is re-anchored too, in either direction.
    const bool forward = contentRate >= 0.0;
    const double tapDelta = tapNow - tapPrev;
    const bool tapJumpedBack = followHost && tapMoved
                               && (forward ? tapDelta < -1.0e-9 : tapDelta > 1.0e-9);
    const bool gridOffTap = followHost && tapMoved
                            && std::abs (tapNow - lastColumnTime) > kMaxContentLag;

    // After a seek, wait at most one tick for a post-seek hop-rate frame and
    // then restart the uniform column grid at its content time. Until it arrives, the
    // stored history is simply frozen for this tick: no columns and, above all, no wipe.
    if (seekResyncPending)
    {
        if (frameScratch.empty())
        {
            if (! history.empty())
                updateLastDrawn (history.back());
            return;
        }
        lastColumnTime = haveNewestFrame ? newestFrameTime : lastColumnTime;
        lastContentTime = lastColumnTime;
        seekResyncPending = false;
        // Draw the new position's column on this same tick: the first post-seek frame is
        // already here, so the display must not wait for the fractional column accumulator.
        columnCarry = juce::jmax (columnCarry, 1.0);
    }
    else if (tapResumed || tapJumpedBack || gridOffTap)
    {
        // The measured stream is live again after a stop, or the host time jumped. Anchor the
        // grid exactly on the newest content time and draw that column on this tick, so the
        // trace resumes at the new content time instead of replaying the stale head.
        lastColumnTime = tapNow;
        lastContentTime = lastColumnTime;
        columnCarry = juce::jmax (columnCarry, 1.0);
    }

    const int steps = pendingColumns (dtSeconds);
    if (steps > 0)
    {
        // Each column sits on a UNIFORM content-time grid, one nominal
        // step apart. The step must not be `span / steps`: the engine publishes
        // in host-block batches, so between two blocks the newest drained frame has not
        // moved and span == 0, which made a whole run of columns share one content time
        // (flat tread) and the next block jump vertically. Instead advance each column by
        // its true SIGNED content step; if the tap has not caught up yet, hold the last
        // column (a clamped/stalled playhead legitimately repeats, it is never extrapolated).
        const double contentNow = haveNewestFrame ? newestFrameTime : lastContentTime;
        double stepContent = contentStepSeconds();
        // A stopped tap has no content rate of its own (a clamped free-run playhead reports
        // 0), so scroll one wall-rate column per column to keep the empty tail advancing.
        if (tapStalled && std::abs (stepContent) < 1.0e-9)
            stepContent = (lastRateSign < 0 ? -1.0 : 1.0) / (kDataTickHz * getScrollSpeed());
        // On a direction flip, distribute the ACTUAL available content span over
        // this tick's columns instead of stepping the nominal amount: the columns fill the
        // span from the previous grid time to the newest frame (catching up to the last
        // forward data first if the grid was behind), so the turn is continuous with no
        // tread/gap and never extrapolates. The first actual DECREASING step is the reverse.
        const int rateSign = contentRate > 0.0 ? 1 : contentRate < 0.0 ? -1 : 0;
        const bool flipped = rateSign != 0 && lastRateSign != 0 && rateSign != lastRateSign;
        if (flipped && haveNewestFrame && steps > 0 && ! tapStalled)
        {
            const double span = contentNow - lastColumnTime;
            if (std::abs (span) > 1.0e-12)
                stepContent = span / (double) steps;
        }
        if (rateSign != 0)
            lastRateSign = rateSign;
        // The grid follows the tap while the stream is live. A stopped tap (the transport
        // paused: host time frozen, or no processBlock) must not pin the grid: without moving
        // past it the trail froze with the last lines on the strip for the whole pause. The
        // grid scrolls at the wall rate instead and every column past the last measurement is
        // empty, so the trace ends; the re-anchor above restarts it on the next tap advance.
        const double contentLimit = tapStalled
            ? lastColumnTime + stepContent * (double) steps : contentNow;
        scrollAndPush (steps, stepContent, contentLimit);
        // lastContentTime follows the direction of travel: forward takes the newest, reverse
        // takes the oldest received content time (both are "the newest data" for that sign).
        if (stepContent > 0.0)
            lastContentTime = juce::jmax (lastContentTime, contentNow);
        else if (stepContent < 0.0)
            lastContentTime = juce::jmin (lastContentTime, contentNow);
    }
    else if (! history.empty())
        updateLastDrawn (history.back());   // keep the drawn-row test seam current
}

void UiSpectrograph::updateTiltLabel()
{
    juce::String s;
    if (displayTilt > 0.0f) s << "+";
    s << juce::String (displayTilt, 1) << " dB/oct";
    tiltLabel.setText (s, juce::dontSendNotification);
}

void UiSpectrograph::updateAxisLabel()
{
    const int pct = juce::roundToInt (axisBlend * 100.0f);
    juce::String s;
    if (pct <= 0)        s = "LOG";
    else if (pct >= 100) s = "LINEAR";
    else                 s = juce::String (pct) + "% LIN";
    axisLabel.setText (s, juce::dontSendNotification);
}

void UiSpectrograph::updateSpeedLabel()
{
    const double factor = kSpeedFactors[juce::jlimit (0, kSpeedModeCount - 1, speedMode)];
    juce::String s = (factor < 1.0) ? juce::String (factor, 2) : juce::String (factor, 0);
    speedLabel.setText (s + "x", juce::dontSendNotification);
}

double UiSpectrograph::getScrollSpeed() const noexcept
{
    return kSpeedFactors[juce::jlimit (0, kSpeedModeCount - 1, speedMode)];
}

// One pixel column is this much content time: the playhead's real advance
// (content seconds per wall second) divided by the nominal 20 * scrollSpeed columns/s.
// The step is SIGNED: negative in reverse, so the stored content times decrease. Only a
// genuinely stopped playhead returns 0 (and freezes the grid: no invented motion).
double UiSpectrograph::contentStepSeconds() const
{
    const double rate = contentRate;
    if (! std::isfinite (rate) || std::abs (rate) < 1.0e-6)
        return 0.0;
    return rate / (kDataTickHz * getScrollSpeed());
}

void UiSpectrograph::nudgeTilt (float delta)
{
    displayTilt = juce::jlimit (-kTiltLimit, kTiltLimit, displayTilt + delta);
    updateTiltLabel();
    // Re-render the STORED history with the new display gain. This never
    // touches spectralTilt or any audio parameter, and it never refills the
    // trail from the current frame. The re-render is requested here and
    // time-sliced by the display tick; the label and the markers update at once.
    requestRerender();
    repaint();
}

void UiSpectrograph::nudgeAxis (float delta)
{
    axisBlend = juce::jlimit (0.0f, 1.0f, axisBlend + delta);
    updateAxisLabel();
    requestRerender();   // the stored columns are re-mapped onto the new axis; no refill
    repaint();
}

void UiSpectrograph::nudgeSpeed (int delta)
{
    const int next = juce::jlimit (0, kSpeedModeCount - 1, speedMode + delta);
    if (next == speedMode)
        return;
    speedMode = next;
    columnCarry = 0.0;   // the new mode starts from a whole column
    updateSpeedLabel();
    // The image column grid is fixed in content time, so a speed change
    // does NOT remap or invalidate the stored history. Only the wall rate changes.
    repaint();
}

void UiSpectrograph::syncTraceInterpolation()
{
    // The connector is always cubic (Catmull-Rom through the neighbouring
    // points). The `interpolationMode` APVTS entry is the per-partial Interpolation and
    // must not touch the display, so this no longer reads any parameter and never
    // re-renders. Kept as a named invariant for the tests and the call sites.
    traceInterp = 1;
}

void UiSpectrograph::paint (juce::Graphics& g)
{
    plotBounds = calculatePlotBounds();
    ensureTrail();

    // After a live height resize, run one crisp data-backed re-render once
    // the drag has settled. On screen that pass is time-sliced on the 60 Hz
    // ticks; the headless path re-renders immediately and exactly.
    if (resizeDirty
        && (getPeer() == nullptr
            || juce::Time::getMillisecondCounterHiRes() >= resizeSettleMs))
    {
        if (getPeer() == nullptr)
            rerenderHistory();
        else
            requestRerender();
    }

    const auto r = getLocalBounds();
    g.setColour (UiTheme::panel);
    g.fillRect (r);
    g.setColour (UiTheme::line);
    g.drawRect (r, 1);

    // Headless/direct paint (the GUI tests): there is no timer, so refresh the newest
    // column from the current hop-rate data here. On screen the 60 Hz tick owns this.
    if (getPeer() == nullptr)
    {
        if (! trailValid)
        {
            advanceTrail (0.0);
        }
        else if (! syntheticHead && ! history.empty())
        {
            // Tests read the engine view and the drawn mapping together; keep the
            // headless head in step with that same view. The on-screen 60 Hz path
            // uses the hop-rate frames/interpolation instead.
            lastView = proc.getEngineSpectrumView();
            DisplayColumn column = makeColumn (lastView);
            if (! recentFrames.empty())
            {
                lastColumnTime = haveNewestFrame ? newestFrameTime : recentFrames.back().time;
                lastContentTime = lastColumnTime;
            }
            column.time = lastColumnTime;
            history.back() = column;
            const int tail = juce::jmin (3, (int) history.size());
            juce::Graphics tg (trail);
            drawHistoryRange (tg, (int) history.size() - tail, tail, trailH);
            updateLastDrawn (column);
        }
    }

    syncTraceInterpolation();
    // The synchronous exact path is the headless/test one; on screen the
    // pending pass is driven by onDisplayTick() within its fixed budget, so paint
    // never stalls (it shows the old image for the columns not redone yet).
    if (trailDirty && ! usesSlicedRerender())
        rerenderHistory();

    const auto plot = plotBounds;
    if (plot.getWidth() <= 1 || plot.getHeight() <= 1)
        return;

    // 1:1 vertically, nearest horizontally: crisp history.
    g.setImageResamplingQuality (juce::Graphics::lowResamplingQuality);
    g.drawImage (trail, plot.getX(), plot.getY(), plot.getWidth(), plot.getHeight(),
                 0, 0, trailW, trailH);

    // Frequency grid: 100 Hz / 1 kHz / 10 kHz. These are frequency labels: the gain
    // tilt never moves them; the log/linear axis blend remaps them with the content.
    const double fMax = topHz (lastView);
    const double labels[3] = { 100.0, 1000.0, 10000.0 };
    g.setFont (juce::Font (juce::FontOptions (9.5f)));
    for (int i = 0; i < 3; ++i)
    {
        const double tF = axisNorm (labels[i], kFMin, fMax, axisBlend);
        const int y = plot.getBottom() - 1 - juce::roundToInt (tF * (double) (plot.getHeight() - 1));
        markerRows[i] = (tF >= 0.0 && tF <= 1.0) ? y - plot.getY() : -1;
        if (markerRows[i] < 0 || y < plot.getY() || y >= plot.getBottom())
            continue;
        g.setColour (UiTheme::line.withAlpha (0.45f));
        g.drawHorizontalLine (y, (float) plot.getX(), (float) plot.getRight());
        g.setColour (UiTheme::muted.withAlpha (0.65f));
        juce::String label = labels[i] >= 1000.0 ? juce::String (labels[i] / 1000.0, 0) + "k"
                                                 : juce::String ((int) labels[i]);
        g.drawText (label, plot.getX() + 2, y - 5, 24, 10,
                    juce::Justification::centredLeft, false);
    }
}

int UiSpectrograph::getMarkerRow (int index) const
{
    return index >= 0 && index < 3 ? markerRows[index] : -1;
}

int UiSpectrograph::getLastDrawnRow (int channel, int partial) const
{
    if (channel < 0 || (size_t) channel >= lastRow.size())
        return -1;
    const auto& rows = lastRow[(size_t) channel];
    if (partial < 0 || (size_t) partial >= rows.size())
        return -1;
    return rows[(size_t) partial];
}

float UiSpectrograph::getLastDrawnHz (int channel, int partial) const
{
    if (channel < 0 || (size_t) channel >= lastHz.size())
        return 0.0f;
    const auto& hz = lastHz[(size_t) channel];
    if (partial < 0 || (size_t) partial >= hz.size())
        return 0.0f;
    return hz[(size_t) partial];
}

int UiSpectrograph::getLastPartialCount (int channel) const
{
    if (channel < 0 || (size_t) channel >= lastRow.size())
        return 0;
    return (int) lastRow[(size_t) channel].size();
}

// Stored display columns, 0 = newest (see the header).
int UiSpectrograph::getHistoryLineCount (int back) const
{
    const int i = (int) history.size() - 1 - back;
    if (i < 0 || i >= (int) history.size())
        return 0;
    return (int) history[(size_t) i].lines.size();
}

float UiSpectrograph::getHistoryHz (int back, int line) const
{
    const int i = (int) history.size() - 1 - back;
    if (i < 0 || i >= (int) history.size())
        return 0.0f;
    const auto& lines = history[(size_t) i].lines;
    if (line < 0 || line >= (int) lines.size())
        return 0.0f;
    return lines[(size_t) line].hz;
}

float UiSpectrograph::getHistoryAmp (int back, int line) const
{
    const int i = (int) history.size() - 1 - back;
    if (i < 0 || i >= (int) history.size())
        return 0.0f;
    const auto& lines = history[(size_t) i].lines;
    if (line < 0 || line >= (int) lines.size())
        return 0.0f;
    return lines[(size_t) line].amp;
}

uint64_t UiSpectrograph::getHistoryKey (int back, int line) const
{
    const int i = (int) history.size() - 1 - back;
    if (i < 0 || i >= (int) history.size())
        return 0;
    const auto& lines = history[(size_t) i].lines;
    if (line < 0 || line >= (int) lines.size())
        return 0;
    return lines[(size_t) line].key;
}

bool UiSpectrograph::getHistoryBreakBefore (int back, int line) const
{
    const int i = (int) history.size() - 1 - back;
    if (i < 0 || i >= (int) history.size())
        return false;
    const auto& lines = history[(size_t) i].lines;
    if (line < 0 || line >= (int) lines.size())
        return false;
    return lines[(size_t) line].breakBefore;
}

bool UiSpectrograph::getHistoryDying (int back, int line) const
{
    const int i = (int) history.size() - 1 - back;
    if (i < 0 || i >= (int) history.size())
        return false;
    const auto& lines = history[(size_t) i].lines;
    if (line < 0 || line >= (int) lines.size())
        return false;
    return lines[(size_t) line].dying;
}

double UiSpectrograph::getHistoryTime (int back) const
{
    const int i = (int) history.size() - 1 - back;
    if (i < 0 || i >= (int) history.size())
        return 0.0;
    return history[(size_t) i].time;
}
