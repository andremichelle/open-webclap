#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include <juce_audio_processors/juce_audio_processors.h>
#include <cstdint>
#include <memory>
#include <vector>
#include "UiHistory.h"

class SpectralStretchAudioProcessor;

// The Follow window is adaptive: at least 10 ms and
// at least two 60 Hz frames of the playhead's live motion, capped at 150 ms.
// kWaveformFollowMinSeconds / ...MaxSeconds live in UiHistory.h with the sizing
// helper; the old fixed 10 ms constant is gone.

// UiWaveform — whole-buffer input history + playhead + A/B wet overlay +
// adaptive Follow (by, live window).
//
// Modes:
//   * whole buffer (default): the used input history (up to the engine's 30 s
//     horizon) maps to the full plot width. While the history is shorter than
//     the horizon this shows as much as exists and draws a large translucent
//     `WARMING UP` pill over the upper-centre of the plot.
//   * Follow (`followPlayhead`): one live window centred on the engine analysis
//     playhead; the playhead stays centred and the waveform scrolls. The window
//     is at least two display frames of playhead motion, so consecutive frames
//     overlap; the footer shows the real span (e.g. `FOLLOW 33 ms`).
//
// Drawing: an ANTIALIASED ENVELOPE, not 1-px
// sticks. The envelope is sampled at every column boundary (sub-column
// interpolation between the decimated buckets / high-resolution samples), then
// filled as a Path built from trapezoids between consecutive boundaries, so
// the top and bottom edges are continuous curves. The full-buffer view
// is FILL ONLY (the old 2-px outline made a 4+ px ribbon that hid the data); the
// Follow view keeps a thin 1-px core for a sub-pixel ribbon. Two source colours
// blend with one fixed mode, Difference:
//   dry A          UiTheme::accent (magenta)
//   wet B          0xff38b8ff (blue)
//   overlap A+B    overlapColour() = per-channel |A - B| (derived, not a third
//                  hard-coded mix)
// playhead WHITE, always 
// The waveform is MONO (the processor pushes the mono mix of L/R).
//
// Data comes from SpectralStretchAudioProcessor::getWaveformSnapshot() (the
// lock-free UI history ring) plus a small read-only copy of the engine's real
// 30 s history around the playhead. That copy is now
// taken live at 60 Hz under the same engine lock as readPos, with the window
// span sized from the live playhead motion, so Follow never flashes and the
// drawn trace is centred on the playhead it shows.
//
// Frame rate: the editor drives one 60 Hz display tick. The
// heavy snapshot copy + envelope-data rebuild stays on the 20 Hz DATA tick
// (`sampleData()`); `onDisplayTick()` reads the playhead metadata and the live
// Follow history copy in one lock and remaps the columns at 60 Hz, so Follow and
// the full-buffer scroll move every frame. `paint()` never recomputes on an
// unchanged snapshot; a direct headless paint (no editor tick) refreshes only when
// the processor's cheap `getUiDataRevision()` or `getUiResetEpoch()` changed, so
// the GUI tests still see the current state (including a just-committed FFT change).
//
// Non-follow cursor: hovering draws a dim ghost line; a left click seeks
// to that input position when FREE RUN is on (audible locate, wet fade-in),
// and otherwise shows a transient large warning that seeking is only
// available in FREE RUN.
//
// Warming: used < capacity, or the short post-reset hold the processor
// publishes after a history-preserving FFT/hop change. A cleared history
// (prepare) stays warming until the 30 s horizon is full; the FFT/hop hold
// is one second of input time so the change is visible without discarding
// the trace.
class UiWaveform : public juce::Component
{
public:
    explicit UiWaveform (SpectralStretchAudioProcessor& p);
    ~UiWaveform() override;

    void paint (juce::Graphics&) override;
    void resized() override;

    // The 20 Hz data tick the editor's 60 Hz display timer calls:
    // pull the processor snapshot and rebuild the cached envelope columns.
    void sampleData();

    // The 60 Hz display tick: read only the cheap playhead metadata and
    // remap/re-scroll the columns from the cached snapshot, so Follow and the
    // full-buffer view move on every frame (the expensive snapshot stays at 20 Hz).
    void onDisplayTick();

    // Non-follow playhead cursor: hover shows a ghost line; a left click
    // seeks audibly (FREE RUN only, otherwise a transient warning is shown). Exposed
    // separately so the headless GUI contract can drive them without a MouseEvent.
    void mouseMove (const juce::MouseEvent&) override;
    void mouseExit (const juce::MouseEvent&) override;
    void mouseDown (const juce::MouseEvent&) override;
    void hoverAt (int componentX);
    void clickAt (int componentX);
    int64_t getSampleAtX (int componentX) const;   // absolute input sample under x
    int getHoverX() const noexcept { return hoverX; }
    juce::String getSeekWarningText() const { return seekWarning; }
    bool isSeekWarningVisible() const noexcept;

    // ---- clean read-only state for the GUI tests --------------------------
    bool getFollowState() const noexcept        { return followPlayhead; }
    bool getWetOverlayState() const noexcept    { return showWet; }
    bool isWarmingUp() const noexcept           { return warming; }
    int getPlayheadX() const noexcept           { return playheadX; }
    int getFollowWindowSamples() const noexcept { return followSamples; }
    int64_t getUsedSamples() const noexcept     { return usedSamples; }
    int64_t getCapacitySamples() const noexcept { return capacitySamples; }
    juce::Rectangle<int> getPlotBounds() const noexcept { return plotBounds; }
    // The large warning pills (empty when not shown). Both live inside the
    // plot; warming is upper-centre, the seek warning lower-centre.
    juce::Rectangle<int> getWarmingPillBounds() const noexcept { return warmingPillBounds; }
    juce::Rectangle<int> getSeekPillBounds() const noexcept { return seekPillBounds; }
    // The warning text size (px), ~2x the old small caption.
    float getWarningFontHeight() const noexcept { return kWarningFontHeight; }
    // Display metric for the warning font, so the full seek text can be gated
    // against the pill width at the minimum editor size.
    int measureWarningTextWidth (const juce::String& text) const;

    // Playhead position inside the 30 s buffer + readout.
    double getPlayheadSeconds() const noexcept  { return playheadSeconds; }
    double getCapacitySeconds() const noexcept  { return capacitySeconds; }
    juce::String getTimeReadoutText() const     { return timeText; }
    juce::String getModeText() const            { return modeText; }

    // Always white — the contrast state is gone.
    juce::Colour getPlayheadColour() const noexcept;

    // Objective cache gates: how many times the envelope columns were
    // rebuilt, and how many 20 Hz data samples this view has taken.
    long long getEnvelopeComputeCount() const noexcept { return envelopeComputes; }
    long long getDataSampleCount() const noexcept      { return dataSamples; }

    // Plot-column queries (x is 0..plotWidth-1) for the A/B overlay gates.
    bool columnHasA (int x) const noexcept;
    bool columnHasB (int x) const noexcept;
    // 0 = nothing, 1 = dry only, 2 = wet only, 3 = both overlapping.
    uint8_t columnKind (int x) const noexcept;
    juce::Colour columnAColour (int x) const noexcept;
    juce::Colour columnBColour (int x) const noexcept;
    juce::Colour columnBlendColour (int x) const noexcept;
    // The column's dry / wet envelope (amplitude -1..1), false when absent.
    bool getColumnEnvelope (int x, bool wet, float& lo, float& hi) const noexcept;
    // The drawn envelope edges in COMPONENT pixels (valid where columnKind != 0).
    float getColumnTopY (int x) const noexcept;
    float getColumnBottomY (int x) const noexcept;

    static juce::Colour inputColour();      // dry A
    static juce::Colour wetColour();        // wet B
    static juce::Colour overlapColour();    // A+B, Difference (|A-B|)

private:
    void refresh();
    void refreshIfNeededForPaint();
    juce::Rectangle<int> calculatePlotBounds() const;
    void computeColumns();
    void updateModeText();
    void drawEnvelopes (juce::Graphics&) const;
    void drawTextRows (juce::Graphics&);
    // Large warning pills: the translucent dark backing is painted BEFORE the
    // envelopes (so the trace is never hidden), the 19 px text AFTER them.
    // Warming is upper-centre, the seek warning lower-centre.
    juce::Rectangle<int> warningPillRect (const juce::String&, bool upper) const;
    void drawWarningBackgrounds (juce::Graphics&);
    void drawWarningText (juce::Graphics&, const juce::String&, const juce::Rectangle<int>&) const;
    void updateLegend();

    // An envelope in amplitude units (-1..1); `has` false when empty.
    struct Envelope { bool has = false; float lo = 0.0f, hi = 0.0f; };

    // Sub-column interpolated envelope at an absolute input position.
    Envelope envelopeAt (double pos, bool wet) const;
    // Amplitude envelope to component pixel y (top <= bottom, >= 1 px tall).
    void bandToPixels (const Envelope& e, float& top, float& bottom) const;
    void storeColumn (int px, const Envelope& a, const Envelope& b);

    SpectralStretchAudioProcessor& proc;

    juce::TextButton followButton;
    juce::TextButton wetButton;
    juce::TextButton resetButton;
    // The RESET button is bound to the automatable bool parameter, so the host
    // automation and the button drive the same edge trigger.
    std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> resetAttachment;
    juce::Label legendA, legendB, legendMix;

    ss::WaveSnapshot snap;
    // 60 Hz playhead metadata (no arrays); computeColumns uses these.
    // liveFollowMono is the one-lock 60 Hz history copy centred on the
    // SAME readPos, reused every tick (no per-tick output allocation).
    double playReadPos = 0.0;
    int64_t playWriteCount = 0;
    double playEffSpeed = 1.0;
    std::vector<float> liveFollowMono;
    // Live 60 Hz WET window copy (lock-free wet-ring read, same range as
    // liveFollowMono). Positions ahead of the playhead are NaN -> absent.
    std::vector<float> liveFollowWet;
    int64_t liveFollowStart = 0;
    bool followPlayhead = false;
    bool showWet = false;
    bool warming = false;
    // Latest snapshot reset metadata (see WaveSnapshot::resetEpoch).
    uint64_t lastResetEpoch = 0;
    int64_t warmUntilWrite = 0;

    int followSamples = 480;
    int playheadX = 0;
    int64_t usedSamples = 0;
    int64_t capacitySamples = 0;

    double playheadSeconds = 0.0;
    double capacitySeconds = 0.0;
    juce::String timeText, modeText;

    // Cache bookkeeping. A headless paint (no ComponentPeer) may do
    // the revision-gated refresh so the GUI tests see current data; a real
    // on-screen editor trusts the 20 Hz data tick instead.
    uint64_t lastDataRevision = ~0ull;
    int lastComputeWidth = -1, lastComputeHeight = -1;
    long long envelopeComputes = 0;
    long long dataSamples = 0;

    juce::Rectangle<int> plotBounds;
    juce::Rectangle<int> warmingPillBounds;
    juce::Rectangle<int> seekPillBounds;
    // 19 px = 2x the old 9.5 px caption/footer warning; the pill adds a few px
    // of dark translucent backing so the text reads over a bright trace.
    static constexpr float kWarningFontHeight = 19.0f;
    static constexpr float kWarningPillPadX = 10.0f;
    static constexpr float kWarningPillPadY = 3.0f;

    // Non-follow cursor / seek / warning state, and the current column
    // mapping used to turn a click x into an absolute input sample.
    int hoverX = -1;
    juce::String seekWarning;
    double seekWarningUntilMs = 0.0;
    double mapStart = 0.0;
    double mapSpan = 1.0;
    int mapWidth = 0;
    void setSeekWarning (const juce::String& text);

    // Per plot column, from the last compute.
    std::vector<uint8_t> kind;
    std::vector<uint8_t> columnA, columnB;
    std::vector<float> aLo, aHi, bLo, bHi;    // amplitude, per column
    std::vector<float> topY, botY;           // component y, per column
    // Envelope edges at the column BOUNDARIES (w + 1), in component y.
    std::vector<float> aTopB, aBotB, bTopB, bBotB;
    std::vector<uint8_t> aHasB, bHasB;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (UiWaveform)
};
