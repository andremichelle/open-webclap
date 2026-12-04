#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include <deque>
#include "SpectralEngine.h"

class SpectralStretchAudioProcessor;

// UiSpectrograph — the narrow right-strip colour spectrogram (,
// reworked and 28).
//
// Scrolling spectrogram: log-frequency vertical axis, time horizontal,
// colour = partial level in dB against a fixed full-scale reference
// (black at the -90 dB floor, magenta at mid level, white at 0 dB).
//
// changes:
//   * the trail keeps its PER-COLUMN display data (frequency + level of every
//     partial at that tick), so a display-parameter change re-renders the
//     existing history instead of refilling it from the newest frame;
//   * resizes are crisp: a width change copies columns 1:1 at nearest quality
//     and a height change re-renders the stored columns at the new row scale
//     (no bilinear blur);
//   * scroll speed (1x-4x, default 2x = two columns per 20 Hz tick) shortens
//     the visible history span; it is display-only;
//   * a display-only frequency bias (+/-24 st) moves the content AND the
//     log-frequency markers; the gain tilt moves neither (only brightness);
//   * band thickness follows an absolute bandwidth, so low partials are
//     fatter than high ones on the log axis;
//   * successive ticks are connected with a vertical segment, so a vibrato is
//     a continuous trace, not separated dots.
//
// (trace continuity, Harmor-style):
//   * every column is joined to its neighbours by a REAL antialiased line
//     between the matched partial rows (nearest log-frequency, up to 4
//     octaves), not by a 0.5-octave-gated vertical segment at one column;
//   * the connector is always a Catmull-Rom curve through the neighbour points
//     (the per-partial Interpolation is a pitch-motion control and is no longer
//     display-facing);
//   * a partial is a thin 1-2 px full-level core plus a soft low-alpha glow
//     that keeps the absolute-bandwidth low-end thickness, instead of a solid
//     fat block.
//
// (trace fidelity + speed modes):
//   * every partial is drawn as a float-coordinate antialiased juce::Path
//     (sub-pixel rows, ~2 px core + soft glow), so a static tone is a flat
//     sub-pixel line and a vibrato is a smooth curve instead of integer row
//     stamps;
//   * the connector uses the engine's read-only partial identity
//     (channel, bank slot, birth generation) instead of nearest frequency:
//     a birth starts a line, a death ends it and no connector crosses a
//     slot reuse, so a start/stop is never drawn as a vertical bar;
//   * scroll speed is exactly 0.25x / 2x / 10x (default 2x) with a
//     fractional columns/second accumulator (20 * speed columns/s), so
//     0.25x pushes one column every four 20 Hz ticks and 10x ten per tick.
//
// (low-frequency support):
//   * the log-frequency axis floor is 5 Hz (was 20 Hz), so a tracked 10 Hz
//     tone is a steady trace a little above the bottom instead of being
//     clamped to a 20 Hz edge; the 100 Hz / 1 kHz / 10 kHz markers still
//     use the same mapping. Display only: the engine's dedicated sub-cut
//     path supplies the low partial (LowBand.cpp).
//
// (60 Hz display tick):
//   * no per-component timer; the editor's single 60 Hz timer repaints the cached
//     trail at 60 Hz.
//
// (hop-rate partial traces + log/linear axis):
//   * the engine publishes its live partials at ~250 Hz (a read-only tap at the
//     existing analysis hop; no DSP change). The spectrograph drains those frames
//     every 60 Hz tick and interpolates each content-time column at its OWN time,
//     so 10x is no longer ten copies of one 20 Hz snapshot.
//   * the nominal column rate is still 20 * speed columns/s; the actual content
//     advance is distributed over those columns, so a clamped live playhead cannot
//     outrun the data and repeat a snapshot.
//   * the semitone bias is replaced by a continuous LOG..LINEAR axis blend
//     (`axisBlend`); content and markers share the same axisNorm() mapping, while
//     the dB/oct gain tilt stays independent.
//
// (uniform content-time columns):
//   * the engine publishes its tap in host-block batches, so between two blocks the
//     newest drained frame does not move. The old `span / steps` column step then gave
//     a whole run of columns the SAME content time (flat treads joined by a jump when
//     the block landed). Every column now advances by one uniform step, the playhead's
//     real content rate divided by the nominal column rate; if the tap has not reached
//     that time yet the column holds (a stopped/clamped playhead legitimately repeats,
//     it is never extrapolated). The step is independent of any audio parameter.
//
// (instant seek, trail kept):
//   * a FREE RUN waveform seek is already instant in the engine, but the tap epoch bump
//     used to make this component wipe the whole trace and redraw it column by column
//     (measured up to hundreds of ms). A seek now KEEPS `history` and `recentFrames`;
//     only the reader cursor is advanced past the pre-seek ring frames, and the column
//     grid is re-anchored on the first post-seek frame. Only a prepare / FFT change
//     still clears the trace.
//
// (pause/resume and a stopped tap):
//   * the tap time is host time while the transport is followed and analysis-content time
//     in free run. While the transport is followed a tap that stops advancing for
//     kTapStallSeconds means the transport stopped, so the grid stops following it and keeps
//     scrolling EMPTY columns at the wall rate: the drawn trace ends at the last measured
//     content instead of the last lines freezing on the strip for the whole pause. (Free run's
//     content time legitimately stops at a clamped playhead, so the display holds there.)
//   * the grid never runs away from the tap: a tap advance after a stall, a tap that moves
//     against the direction of travel (a host clock that jumped back on resume, a locate or
//     loop), and a grid left more than kMaxContentLag from the tap all re-anchor the grid on
//     the newest content time and draw that column on the same tick. A pause whose host clock
//     resumed from the paused playhead therefore resumes the trace at the new content time
//     within one display tick, with no manual UI refresh;
//   * a frame that re-measures a content time already in the recent window replaces that
//     frame, so the newest measurement at a time wins: a stopped tap that re-reports the same
//     time with no partials ends the trace at the stop instead of holding an older line.
//
// (AXIS/TILT re-render without a freeze):
//   * a display change recolours the stored history in colour-bucket batches: one
//     strokePath per level bucket and part instead of six per partial, inside a
//     1-column local image that is blitted into place (exact live-tail identity);
//   * on screen the pass is time-sliced over the 60 Hz ticks with a 4 ms budget: the
//     newest columns update first, the rest keep the old image, and a burst of AXIS /
//     TILT changes coalesces into one pending pass. The label and markers update at once;
//   * a headless component (no peer), repaintTrail() and flushPendingRerender() keep
//     the synchronous exact path so the pixel gates stay strict.
//
// Test seams (read-only display state; no audio involvement):
//   `advanceTrail()` advances the content-time columns by a supplied dt (default
//   1/20) — the headless tests call it to build a time history; `getTrailImage()`/
//   `getTrailWidth()` expose the trail, `rowForHz()`/`rowForHzFloat()` and
//   `getLastDrawnRow()` the drawn mapping; `getMarkerRow()` the axis marker
//   positions; `getDisplayTilt/AxisBlend/ScrollSpeed()` and `getSpeedMode()` the
//   display-only controls; `getTraceInterpolation()` the connector mode (always 1 = cubic
// since); `pushTestColumn` / `pushIdentifiedColumn` build synthetic
// histories; `getHistorySize`/`getHistoryTime`/`getHistoryLineCount`
//   /`getHistoryHz()`/`getHistoryAmp()` read the stored per-column data without
// touching the engine. `hasPendingRerender`/`getPendingRerenderColumns`
//   report the sliced pass, `runRerenderSlice()` drives one budgeted slice, and
//   `flushPendingRerender()`/`settleForTest()` finish it exactly; `setSlicedRerenderForTest()`
//   makes the headless test behave like the on-screen (peer-attached) path.
//   `setConnectorsOnlyForTest()` rasterises the connector paths alone (no cores or glow)
//   so the pillar gate measures a connector's vertical run on its own.
//
// The controls are DISPLAY-ONLY and never write an audio parameter.
class UiSpectrograph : public juce::Component,
                       public juce::SettableTooltipClient
{
public:
    explicit UiSpectrograph (SpectralStretchAudioProcessor& p);
    ~UiSpectrograph() override;

    void paint (juce::Graphics&) override;
    void resized() override;

    // The editor's 60 Hz display tick calls this: drain the engine's hop-rate
    // partial tap, advance the content-time column grid by 1/60 s and repaint. The
    // spectrograph itself runs at 60 Hz now (the data is timestamped, not a 20 Hz stamp).
    void onDisplayTick();

    // Display-only controls (never write an audio parameter).
    float getDisplayTilt() const noexcept { return displayTilt; }      // dB/oct
    // 0 = log axis, 1 = linear axis, in between a log/linear blend. Replaces
    // the old semitone frequency offset (which moved content and markers together).
    float getAxisBlend() const noexcept { return axisBlend; }
    // The scroll factor in use: exactly 0.25, 2 or 10.
    double getScrollSpeed() const noexcept;
    int   getSpeedMode() const noexcept { return speedMode; }          // 0 / 1 / 2
    static constexpr int kSpeedModeCount = 3;
    // The connector mode the trail is drawn with. Always 1
    // (cubic); kept as a read-only test seam so the display-independence gate can assert it.
    int   getTraceInterpolation() const noexcept { return traceInterp; }
    juce::Rectangle<int> getPlotBounds() const noexcept { return plotBounds; }

    // One trail data tick: advance the content-time column grid by `dtSeconds`
    // (the editor passes 1/60; the headless tests keep the default 1/20). The headless
    // tests call this directly to build a time history.
    void advanceTrail (double dtSeconds = 1.0 / kDataTickHz);

    // Display-only test seam: push one synthetic trail tick from
    // (Hz, linear amplitude) pairs. It builds the on-screen history exactly
    // like a real tick and never touches the engine or an audio parameter;
    // `gui_tests` uses it to gate the trace shape without engine leakage.
    void pushTestColumn (const std::vector<std::pair<float, float>>& lines);

    // Same, with an explicit per-line identity: columns with the same
    // `id` are the same partial; a changed/absent id starts/ends a line. Used
    // by the birth/death gate.
    struct TestTraceLine { float hz = 0.0f; float amp = 0.0f; int id = 0; };
    void pushIdentifiedColumn (const std::vector<TestTraceLine>& lines);

    // Display-only test seam: drop the stored history and start from
    // an empty trail (used before a new stress run; never touches the engine).
    void clearTrail();

    // Display-only bulk feed: while enabled, advanceTrail
    // scrolls the stored columns without rasterising each intermediate step, then
    // repaintTrail() re-renders the final history once. Used only by the snapshot
    // fixture; the live 60 Hz path never enables it.
    void setBulkFeed (bool shouldBeOn) noexcept { bulkFeed = shouldBeOn; }
    void repaintTrail();

    // Display changes (AXIS / TILT, and the settled height resize) mark the
    // stored history for a full re-render. On screen that pass is
    // time-sliced over the 60 Hz ticks with a fixed budget, newest columns first, so
    // no message-thread call stalls; the columns not yet redone keep the old image and
    // every axis/tilt change coalesces into this one pending pass. A headless component
    // (no peer) and repaintTrail()/flushPendingRerender() still re-render synchronously
    // and exactly, so the pixel gates stay strict.
    static constexpr double kRerenderBudgetMs = 4.0;   // per display tick (gate <= 6 ms)
    bool hasPendingRerender() const noexcept { return trailDirty; }
    int  getPendingRerenderColumns() const noexcept;   // stored columns not yet redone
    // One budgeted slice of the pending pass; returns true when the pass is finished.
    bool runRerenderSlice (double budgetMs = kRerenderBudgetMs);
    // Exact synchronous finish (headless paint / settle / snapshot fixture).
    void flushPendingRerender();
    void settleForTest() { flushPendingRerender(); }
    // Tests may behave as if a peer were attached: paint and onDisplayTick
    // then take the time-sliced on-screen path instead of the synchronous headless one.
    void setSlicedRerenderForTest (bool shouldBeOn) noexcept { slicedRerenderForTest = shouldBeOn; }
    // Display-only test seam: rasterise only the connector paths, without the
    // point cores or their glow. The pillar gate scans this image so a vertical
    // connector segment is measured on its own, never merged with a line's band.
    void setConnectorsOnlyForTest (bool shouldBeOn) noexcept { connectorsOnlyForTest = shouldBeOn; }
    // Number of same-identity connector seams the last repaintTrail() pass skipped
    // because the engine tap jumped there. Display-only renderer probe.
    int getJumpBreaksSkippedForTest() const noexcept { return jumpBreaksSkipped; }

    // Trail state for the hard gates.
    static constexpr int kTrailMax = 2208;   // 57.5 % of a 3840-wide window
    static constexpr double kDataTickHz = 20.0;
    int getTrailWidth() const noexcept  { return trailW; }
    int getTrailHeight() const noexcept { return trailH; }
    // Visible history span. The image column grid is fixed in CONTENT time: one column
    // is 1/20 s of content, so getContentSeconds() is constant. The WALL span depends on
    // the scroll speed: at 10x the same content crosses the strip ten times faster.
    double getContentSeconds() const noexcept
    {
        return (double) trailW / kDataTickHz;
    }
    double getTrailSeconds() const noexcept
    {
        return (double) trailW / (kDataTickHz * getScrollSpeed());
    }
    // Fractional scroll accumulator and the number of columns pushed
    // so far (read-only test seams for the 0.25x / 2x / 10x gate).
    double getColumnCarry() const noexcept { return columnCarry; }
    long long getPushedColumnCount() const noexcept { return pushedColumns; }
    juce::Image& getTrailImage() noexcept { return trail; }

    // Log-frequency row mapping actually used to draw (trail coordinates,
    // 0 = top). Applies the display frequency bias (the markers use it too).
    int rowForHz (double hz) const;
    // The same mapping with sub-pixel rows (the trace's coordinate).
    float rowForHzFloat (double hz) const;

    // Marker rows for 100 Hz / 1 kHz / 10 kHz in PLOT coordinates (0 = top of
    // the plot); -1 when the marker is outside the displayed axis. These move
    // with the frequency bias and stay put under the gain tilt.
    int getMarkerRow (int index) const;   // 0 = 100 Hz, 1 = 1 kHz, 2 = 10 kHz

    int getLastDrawnRow (int channel, int partial) const;
    float getLastDrawnHz (int channel, int partial) const;
    int getLastPartialCount (int channel) const;

    // Read-only test seam: the stored display columns (0 = newest), each with
    // its own content time and its strongest/tracked partial. The staircase gate reads
    // the per-column float drawn row before the rasteriser rounds it to pixels; they never
    // touch the engine or the audio path.
    int getHistorySize() const noexcept { return (int) history.size(); }
    int getHistoryLineCount (int back) const;
    float getHistoryHz (int back, int line) const;
    float getHistoryAmp (int back, int line) const;
    // True when the engine tap jumped this identity between the previous stored
    // column and this one, so the trace must break there (read-only display state).
    bool getHistoryBreakBefore (int back, int line) const;
    // Engine identity of a stored line (channel, slot, birth), so the reverse gate can
    // prove the same partial connects across the speed change. Display-only.
    uint64_t getHistoryKey (int back, int line) const;
    bool getHistoryDying (int back, int line) const;   // engine dying metadata of a stored line
    double getHistoryTime (int back) const;
    // Content time of the newest drained tap frame that actually carried a line (the
    // engine's last published partial), and of the newest frame marker (which may be empty).
    // Read-only display state used by the trail-fidelity gate.
    double getNewestLineTime() const noexcept
    {
        for (auto it = recentFrames.rbegin(); it != recentFrames.rend(); ++it)
            if (! it->lines.empty())
                return it->time;
        return newestFrameTime;
    }
    double getNewestFrameTime() const noexcept { return newestFrameTime; }

    // Read-only test seams for the UI==engine trace gate: the exact hop-rate frames the
    // display interpolated (engine tap lines), and the content step of one column. Display
    // state only; no engine/audio path reads these.
    int getRecentFrameCount() const noexcept { return static_cast<int> (recentFrames.size()); }
    double getRecentFrameTime (int f) const noexcept
    {
        return (f >= 0 && f < static_cast<int> (recentFrames.size()))
                   ? recentFrames[static_cast<size_t> (f)].time : 0.0;
    }

    // Read-only trail time state for the re-anchor gates: the content time of the newest stored
    // column, the newest data-bearing content time it was sampled from, and the signed content
    // rate of the column grid (host seconds while followed, content seconds in free run).
    double getLastColumnTime() const noexcept { return lastColumnTime; }
    double getLastContentTime() const noexcept { return lastContentTime; }
    double getContentRate() const noexcept { return contentRate; }
    int getRecentFrameLineCount (int f) const noexcept
    {
        return (f >= 0 && f < static_cast<int> (recentFrames.size()))
                   ? static_cast<int> (recentFrames[static_cast<size_t> (f)].lines.size()) : 0;
    }
    uint64_t getRecentFrameKey (int f, int line) const noexcept
    {
        const auto& fr = recentFrames[static_cast<size_t> (f)];
        return (line >= 0 && line < static_cast<int> (fr.lines.size()))
                   ? fr.lines[static_cast<size_t> (line)].key : 0;
    }
    float getRecentFrameHz (int f, int line) const noexcept
    {
        const auto& fr = recentFrames[static_cast<size_t> (f)];
        return (line >= 0 && line < static_cast<int> (fr.lines.size()))
                   ? fr.lines[static_cast<size_t> (line)].hz : 0.0f;
    }
    float getRecentFrameAmp (int f, int line) const noexcept
    {
        const auto& fr = recentFrames[static_cast<size_t> (f)];
        return (line >= 0 && line < static_cast<int> (fr.lines.size()))
                   ? fr.lines[static_cast<size_t> (line)].amp : 0.0f;
    }
    bool getRecentFrameDying (int f, int line) const noexcept
    {
        const auto& fr = recentFrames[static_cast<size_t> (f)];
        return (line >= 0 && line < static_cast<int> (fr.lines.size()))
                   ? fr.lines[static_cast<size_t> (line)].dying : false;
    }
    double getColumnStep() const noexcept { return columnStep; }

private:
    // One partial as displayed at one column: PRE-tilt linear amplitude and the
    // rendered frequency. The display gain and the frequency axis are applied when
    // the column is rendered from this data. `key` is the engine identity
    // (channel, slot, birth) — a re-born partial starts a new trace.
    struct DisplayLine
    {
        float hz = 0.0f;
        float amp = 0.0f;
        uint64_t key = 0;
        bool dying = false;        // engine metadata: a dying tail's pitch is constant
        bool breakBefore = false;  // the engine tap jumped between the previous column and this one
    };
    struct IdEntry
    {
        uint64_t key = 0;
        int index = 0;
    };
    struct DisplayColumn
    {
        double time = 0.0;               // content time of this column, seconds
        std::vector<DisplayLine> lines;   // sorted ascending by hz
        std::vector<IdEntry> byId;        // sorted by identity key
    };
    // A short recent window of the engine's hop-rate partial frames, used to
    // interpolate each content-time column. Only the frames bracketing the columns being
    // pushed are needed; the image itself stores the long history.
    struct RecentFrame
    {
        double time = 0.0;
        std::vector<ss::PartialFrameLine> lines;   // sorted by key
        // Identities whose renderFreq jumped (more than kFrameJumpOct) from this
        // frame's predecessor; sorted, so a column can binary-search the break.
        std::vector<uint64_t> jumpKeys;
    };

    juce::Rectangle<int> calculatePlotBounds() const;
    void ensureTrail();
    DisplayColumn makeColumn (const ss::SpectrumView& view) const;
    // Interpolate the recent hop-rate frames at a content time (seconds). `previousTime`
    // is the content time of the previously stored column; the engine-frame jump between
    // the two is what flags a discontinuous line (breakBefore).
    DisplayColumn makeColumnAt (double time, double previousTime, bool havePrevious);
    void buildColumnIndex (DisplayColumn& column) const;
    void appendRecentFrames (const std::vector<ss::PartialLineView>& lines,
                             bool keepEmptyFrames = false);
    // Recompute, for every recent frame, the identities whose renderFreq jumped from
    // the previous frame in time (the engine path's discontinuities).
    void markFrameJumps();
    void pruneRecentFrames();
    void updateLastDrawn (const DisplayColumn& newest);
    // Draw one display column: its antialiased float-coordinate core + glow,
    // plus the interpolated connector half-segments towards the previous and
    // the next column. A connector is drawn only when the same
    // partial identity is present in the neighbour; a null `next` is the live
    // head (no outgoing half yet).
    void drawColumn (juce::Graphics&, int x, int width, int height,
                     const DisplayColumn& column,
                     const DisplayColumn* previous,
                     const DisplayColumn* next,
                     const DisplayColumn* previous2,
                     const DisplayColumn* next2);
    // Redraw a run of stored columns from their data (the tail after a tick,
    // or the whole history after a display change). Every column is drawn the
    // same way, so a live tail and a later re-render are identical.
    void drawHistoryRange (juce::Graphics&, int fromX, int count, int height);
    void syncTraceInterpolation();
    void fillTrail (const ss::SpectrumView& view);
    void scrollAndPush (int steps, double stepContent, double contentLimit);
    // SIGNED content seconds represented by one pixel column at the playhead's
    // real advance (negative in reverse; 0 only when the playhead is stopped).
    double contentStepSeconds() const;
    void pushColumn (const DisplayColumn& column, int steps);   // synthetic seams
    int  pendingColumns (double seconds);   // consume columns/s accumulator 
    void rerenderHistory();
    // Mark the whole stored history for an exact re-render. On screen the
    // pass is sliced by runRerenderSlice(); calling it again restarts/coalesces to one
    // pending pass at the latest display values.
    void requestRerender();
    // Redraw pending columns from the right (newest) until budgetMs elapsed.
    bool slicePendingRerender (double budgetMs);
    bool usesSlicedRerender() const noexcept
    {
        return getPeer() != nullptr || slicedRerenderForTest;
    }
    float bandHalfWidthRows (double hz, int height) const;
    void updateTiltLabel();
    void updateAxisLabel();
    void updateSpeedLabel();
    void nudgeTilt (float delta);
    void nudgeAxis (float delta);
    void nudgeSpeed (int delta);

    SpectralStretchAudioProcessor& proc;

    juce::TextButton tiltDown, tiltUp;
    juce::Label tiltLabel;
    juce::TextButton axisDown, axisUp;
    juce::Label axisLabel;
    juce::TextButton speedDown, speedUp;
    juce::Label speedLabel;

    juce::Image trail;
    int trailW = 0, trailH = 0;
    bool trailValid = false;
    bool trailDirty = false;          // a full re-render pass is pending/running
    int  rerenderNext = -1;           // next trail column to redraw (right -> left)
    bool slicedRerenderForTest = false;   // simulate an on-screen peer in tests
    bool connectorsOnlyForTest = false;   // rasterise connectors alone (pillar gate)
    bool bulkFeed = false;            // suppress per-step drawing while bulk-feeding
    bool resizeDirty = false;         // height changed: crisp re-render after settle
    double resizeSettleMs = 0.0;
    bool syntheticHead = false;       // head came from pushTestColumn (test seam)
    int jumpBreaksSkipped = 0;        // connectors skipped for an engine jump (renderer probe)
    ss::SpectrumView lastView;

    // One entry per displayed column, oldest first; size == trailW.
    std::deque<DisplayColumn> history;

    // Hop-rate frames around the newest column, and the content time of the
    // newest column. The column grid is fixed at 1/kDataTickHz seconds of content.
    std::deque<RecentFrame> recentFrames;
    std::vector<ss::PartialLineView> frameScratch;
    double lastColumnTime = 0.0;
    double lastContentTime = 0.0;
    // Content seconds represented by one display column (the uniform grid step, signed).
    // A column is a time interval: a transient measured just before the column time is still
    // part of it, so the newest stored frame may be drawn for at most this long after its
    // timestamp. Beyond it the column is empty (a trace ends at the engine's death time).
    double columnStep = 1.0 / 20.0;
    // The content time of the frame most RECENTLY received (in reverse this is the
    // smallest time, so it is not recentFrames.back()), and the SIGNED content rate used by
    // the uniform column grid (content seconds per wall second; refreshed at 60 Hz).
    double newestFrameTime = 0.0;
    bool haveNewestFrame = false;
    double contentRate = 1.0;
    int lastRateSign = 0;              // +1 forward / -1 reverse, for the flip resync
    int lastViewPhase = 0;
    // A seek bumped the tap epoch but must NOT clear the stored trace. Wait for
    // the first post-seek hop-rate frame, then restart the column grid there (content time in
    // free-run, host time when the transport is followed).
    bool seekResyncPending = false;
    // The tap time base of the previous display tick (host time while the host transport is
    // followed, analysis/content time in free-run). A change re-anchors the column grid so
    // the switch never leaves a fixed time offset in the drawn history.
    bool transportFollowSeen = false;
    // Tap advance tracking for the stopped-stream death and the pause/resume re-anchor:
    // the newest tap time seen, how long (wall seconds supplied to advanceTrail) it has not
    // advanced, and the latched stall state (see kTapStallSeconds).
    double lastTapTime = 0.0;
    bool haveTapTime = false;
    double tapStallSeconds = 0.0;
    bool tapStalled = false;

    // What the last drawn column used (for the display gates).
    std::vector<std::vector<int>> lastRow;
    std::vector<std::vector<float>> lastHz;

    float displayTilt = 0.0f;         // dB/oct, display gain
    float axisBlend = 0.0f;           // 0 log.. 1 linear
    int   speedMode = 1;              // 0 = 0.25x, 1 = 2x, 2 = 10x
    double columnCarry = 0.0;         // fractional columns pending
    long long pushedColumns = 0;      // total columns pushed (test seam)
    int   traceInterp = 1;            // always 1 = cubic; no parameter dependence
    juce::Rectangle<int> plotBounds;
    int markerRows[3] = { -1, -1, -1 };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (UiSpectrograph)
};
