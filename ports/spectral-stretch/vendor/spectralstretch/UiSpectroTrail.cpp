#include "UiSpectrograph.h"
#include "UiSpectroTrace.h"

#include <algorithm>
#include <cmath>

// Trail DATA half of UiSpectrograph: the per-column display history,
// the resize-safe trail image, the scroll accumulator, the test-column seams and
// the display mapping. The control/host half lives in UiSpectrograph.cpp and the
// per-column trace drawing in UiSpectroTrailDraw.cpp; all three are one class,
// so component IDs, the public test seams and the renderer are unchanged.

using namespace ui_spectro;

namespace
{
    constexpr int kSyntheticChannel = 4096;  // test lines never collide with L/R
}

juce::Colour ui_spectro::trailBase() { return juce::Colour (0xff0a0710); }

// Level map: t = (dB + 90) / 90.
//   floor (-90 dB) -> black, mid (-45 dB) -> magenta, 0 dB -> white.
juce::Colour ui_spectro::heatColour (float t)
{
    t = juce::jlimit (0.0f, 1.0f, t);
    struct Stop { float t; juce::uint32 argb; };
    static const Stop stops[] = {
        { 0.00f, 0xff0a0710 }, { 0.18f, 0xff2a0a3a }, { 0.38f, 0xff8a10a0 },
        { 0.50f, 0xffd000c8 }, { 0.68f, 0xffff3bdf }, { 0.85f, 0xffff9cee },
        { 1.00f, 0xffffffff },
    };
    constexpr int n = (int) (sizeof (stops) / sizeof (stops[0]));
    for (int i = 0; i < n - 1; ++i)
    {
        if (t <= stops[i + 1].t)
        {
            const float u = (t - stops[i].t) / (stops[i + 1].t - stops[i].t);
            return juce::Colour (stops[i].argb)
                .interpolatedWith (juce::Colour (stops[i + 1].argb), u);
        }
    }
    return juce::Colour (stops[n - 1].argb);
}

double ui_spectro::topHz (const ss::SpectrumView& view)
{
    const double fs = view.sampleRate > 0.0 ? view.sampleRate : 48000.0;
    return juce::jmax (2.0 * kFMin, juce::jmin (kFMaxDefault, fs * 0.5));
}

void UiSpectrograph::pushTestColumn (const std::vector<std::pair<float, float>>& lines)
{
    // Display-only test seam (no engine read, no audio parameter).
    // Each pair keeps its input index as its identity, so successive ticks are
    // the same partials even when frequencies move.
    syncTraceInterpolation();
    ensureTrail();
    if (trailW <= 0 || trailH <= 0)
        return;

    DisplayColumn column;
    int index = 0;
    for (const auto& line : lines)
    {
        if (line.first > 0.0f && line.second > 0.0f)
        {
            DisplayLine dl;
            dl.hz = line.first;
            dl.amp = line.second;
            dl.key = identityKey (kSyntheticChannel, index, 0);
            column.lines.push_back (dl);
        }
        ++index;
    }
    std::sort (column.lines.begin(), column.lines.end(),
               [] (const DisplayLine& a, const DisplayLine& b) { return a.hz < b.hz; });
    buildColumnIndex (column);

    if (! trailValid)
    {
        history.assign ((size_t) trailW, DisplayColumn {});
        juce::Graphics g (trail);
        g.fillAll (trailBase());
        trailValid = true;
    }
    else if (trailDirty)
    {
        rerenderHistory();
    }

    // Fractional columns/second accumulator: one synthetic tick
    // is one 20 Hz data tick, so 0.25x pushes one column every four ticks.
    const int steps = pendingColumns (1.0 / kDataTickHz);
    pushColumn (column, steps);
    syntheticHead = true;
}

void UiSpectrograph::pushIdentifiedColumn (const std::vector<TestTraceLine>& lines)
{
    syncTraceInterpolation();
    ensureTrail();
    if (trailW <= 0 || trailH <= 0)
        return;

    DisplayColumn column;
    for (const auto& line : lines)
    {
        if (line.hz <= 0.0f || line.amp <= 0.0f)
            continue;
        DisplayLine dl;
        dl.hz = line.hz;
        dl.amp = line.amp;
        dl.key = identityKey (kSyntheticChannel, line.id, 0);
        column.lines.push_back (dl);
    }
    std::sort (column.lines.begin(), column.lines.end(),
               [] (const DisplayLine& a, const DisplayLine& b) { return a.hz < b.hz; });
    buildColumnIndex (column);

    if (! trailValid)
    {
        history.assign ((size_t) trailW, DisplayColumn {});
        juce::Graphics g (trail);
        g.fillAll (trailBase());
        trailValid = true;
    }
    else if (trailDirty)
    {
        rerenderHistory();
    }

    const int steps = pendingColumns (1.0 / kDataTickHz);
    pushColumn (column, steps);
    syntheticHead = true;
}

void UiSpectrograph::clearTrail()
{
    ensureTrail();
    if (trailW <= 0 || trailH <= 0)
        return;
    history.assign ((size_t) trailW, DisplayColumn {});
    juce::Graphics g (trail);
    g.fillAll (trailBase());
    trailValid = true;
    trailDirty = false;
    rerenderNext = -1;
    syntheticHead = false;
    columnCarry = 0.0;
    lastColumnTime = 0.0;
    lastContentTime = 0.0;
    columnStep = 1.0 / kDataTickHz;
    // Start the newest-frame tracking fresh; the next display tick seeds it.
    haveNewestFrame = false;
    newestFrameTime = 0.0;
    contentRate = 1.0;   // pre-play default; the next 60 Hz tick replaces it
    lastRateSign = 0;
    seekResyncPending = false;   // a fresh trail has no seek to re-anchor
    transportFollowSeen = false; // and it must re-anchor on the next tick's time base
    haveTapTime = false;         // the next tap frame seeds the stall clock
    lastTapTime = 0.0;
    tapStallSeconds = 0.0;
    tapStalled = false;
}

int UiSpectrograph::pendingColumns (double seconds)
{
    // columns/second = kDataTickHz * speed. The display timer runs at
    // 60 Hz and passes its elapsed seconds; the nominal column rate is still
    // 20*speed cols/s. advanceTrail() then distributes the ACTUAL content advance
    // over those columns (see scrollAndPush).
    columnCarry += kDataTickHz * getScrollSpeed() * juce::jmax (0.0, seconds);
    if (columnCarry < 0.0)
        columnCarry = 0.0;
    int steps = (int) std::floor (columnCarry + 1.0e-9);
    if (steps > 0)
        columnCarry -= (double) steps;
    if (columnCarry < 0.0)
        columnCarry = 0.0;
    return steps;
}

void UiSpectrograph::pushColumn (const DisplayColumn& column, int steps)
{
    steps = juce::jlimit (0, juce::jmax (0, trailW), steps);
    if (steps <= 0 || trailW <= 1 || trailH <= 0)
        return;
    for (int k = 0; k < steps; ++k)
    {
        trail.moveImageSection (0, 0, 1, 0, trailW - 1, trailH);
        DisplayColumn stamped = column;
        // One synthetic tick supplies one content sample; at a scroll speed above 1x
        // it occupies several display columns. They share the sample's content time,
        // so the drawn trace reads it as one held sample, not as a hold-tick step.
        stamped.time = lastColumnTime;
        history.push_back (std::move (stamped));
        while ((int) history.size() > trailW)
            history.pop_front();
        ++pushedColumns;
    }
    // The image and history scrolled left, so a running sliced re-render
    // boundary scrolls with them; once the last old column leaves, the pass is done.
    if (trailDirty)
    {
        rerenderNext -= steps;
        if (rerenderNext < 0)
        {
            trailDirty = false;
            rerenderNext = -1;
        }
    }
    // The new columns + the previous columns whose successor just changed.
    const int tail = juce::jmin (steps + 3, trailW);
    juce::Graphics g (trail);
    drawHistoryRange (g, trailW - tail, tail, trailH);
    lastColumnTime += (double) steps / kDataTickHz;
    if (! history.empty())
        updateLastDrawn (history.back());
}

void UiSpectrograph::ensureTrail()
{
    // The trail is one column per display pixel. A WIDTH
    // change copies the history right-aligned 1:1 at nearest quality (exact
    // columns, no horizontal halo). A HEIGHT change re-renders the stored
    // columns at the new height: the data is frequency/level, so the redraw is
    // exact (no bilinear row blur) and the whole history is kept.
    const int w = juce::jlimit (1, kTrailMax, juce::jmax (1, plotBounds.getWidth()));
    const int h = juce::jmax (1, plotBounds.getHeight());
    if (trail.isValid() && trailW == w && trailH == h)
        return;

    const int oldW = trailW, oldH = trailH;
    const bool hadValid = trail.isValid() && oldW > 0 && oldH > 0;
    const bool heightChanged = hadValid && h != oldH;

    juce::Image next (juce::Image::ARGB, w, h, true);
    {
        juce::Graphics g (next);
        g.fillAll (trailBase());
        if (hadValid && ! heightChanged)
        {
            const int dx = w - oldW;
            const int srcX = juce::jmax (0, -dx);
            const int dstX = juce::jmax (0, dx);
            const int cw = juce::jmin (oldW - srcX, w - dstX);
            if (cw > 0)
            {
                g.setImageResamplingQuality (juce::Graphics::lowResamplingQuality);
                g.drawImage (trail, dstX, 0, cw, h, srcX, 0, cw, oldH);
            }
        }
        else if (hadValid && heightChanged)
        {
            // Cheap placeholder during a live resize: scale the old image
            // into the new height. The crisp data-backed redraw is deferred until the
            // drag settles (or runs immediately for a headless paint).
            g.setImageResamplingQuality (juce::Graphics::lowResamplingQuality);
            g.drawImage (trail, 0, 0, w, h, 0, 0, oldW, oldH);
        }
    }

    // Keep the per-column display data aligned with the image: widening pads
    // the OLD end with empty columns, narrowing drops the oldest columns.
    const int delta = w - (int) history.size();
    if (delta > 0)
        history.insert (history.begin(), (size_t) delta, DisplayColumn {});
    else if (delta < 0)
        history.erase (history.begin(), history.begin() + (size_t) juce::jmin (-delta, (int) history.size()));

    trail = std::move (next);
    trailW = w;
    trailH = h;

    // Keep a running sliced pass aligned with the image: a width resize
    // copies the columns right-aligned (so the boundary moves by the width delta);
    // a height resize scales the placeholder, so the whole history must be redone.
    if (trailDirty || resizeDirty)
    {
        if (rerenderNext < 0 || ! hadValid || heightChanged)
            rerenderNext = w - 1;
        else
            rerenderNext += w - oldW;
        rerenderNext = juce::jlimit (-1, w - 1, rerenderNext);
        if (rerenderNext < 0)
        {
            // The last old column was narrowed/scrolled off the strip: every visible
            // column now shows the new display state.
            trailDirty = false;
            rerenderNext = -1;
        }
    }

    if (hadValid && heightChanged)
    {
        // Live resize: keep the cheap scaled placeholder and defer the
        // crisp re-render until the drag has been quiet for ~120 ms. Headless tests
        // (no peer) still get the exact re-render immediately.
        if (getPeer() == nullptr)
            rerenderHistory();
        else
        {
            resizeDirty = true;
            resizeSettleMs = juce::Time::getMillisecondCounterHiRes() + 120.0;
        }
    }
    // A pending display re-render (trailDirty) stays pending and is sliced on screen.
}

void UiSpectrograph::buildColumnIndex (DisplayColumn& column) const
{
    // One identity -> line lookup per column, sorted for binary
    // search. Rebuilt whenever a column is made or the history is re-stored.
    column.byId.clear();
    column.byId.reserve (column.lines.size());
    for (int i = 0; i < (int) column.lines.size(); ++i)
    {
        const auto& l = column.lines[(size_t) i];
        column.byId.push_back ({ l.key, i });
    }
    std::sort (column.byId.begin(), column.byId.end(),
               [] (const IdEntry& a, const IdEntry& b) { return a.key < b.key; });
}

UiSpectrograph::DisplayColumn UiSpectrograph::makeColumn (const ss::SpectrumView& view) const
{
    DisplayColumn column;
    // MONO image: every channel's partials, per-row maximum at render time.
    // renderFreq falls back to the measured freq. The identity
    // keeps a channel's partial distinct from the other channel's
    // partial in the same bank slot.
    for (int c = 0; c < (int) view.channels.size(); ++c)
        for (const auto& part : view.channels[(size_t) c].partials)
        {
            const float hz = part.renderFreq > 0.0f ? part.renderFreq : part.freq;
            if (part.amp <= 1.0e-6f || hz <= 0.0f)
                continue;
            DisplayLine dl;
            dl.hz = hz;
            dl.amp = part.amp;
            dl.key = ss::partialKey (c, part.slot, part.birth);
            dl.dying = part.dying;
            column.lines.push_back (dl);
        }
    std::sort (column.lines.begin(), column.lines.end(),
               [] (const DisplayLine& a, const DisplayLine& b) { return a.hz < b.hz; });
    buildColumnIndex (column);
    return column;
}

// Append the new hop-rate frames to the short recent window. Each frame's
// lines are sorted by identity key so makeColumnAt() can binary-search the bracketing
// frame. Frames are dropped once they are outside the current content-time window
// (the image itself keeps the long history).
void UiSpectrograph::appendRecentFrames (const std::vector<ss::PartialLineView>& lines,
                                         bool keepEmptyFrames)
{
    if (lines.empty())
        return;

    RecentFrame frame;
    bool have = false;
    double frameTime = 0.0;

    auto flush = [&]
    {
        if (! have)
            return;
        std::sort (frame.lines.begin(), frame.lines.end(),
                   [] (const ss::PartialFrameLine& a, const ss::PartialFrameLine& b)
                   { return a.key < b.key; });
        // The last frame appended is the most recently RECEIVED one. In reverse the
        // frames arrive in descending content time, so this is not recentFrames.back().
        newestFrameTime = frame.time;
        haveNewestFrame = true;
        // A frame that re-measures a time already in the window replaces that measurement:
        // the newest reading at a content time wins. A stopped tap re-reports the same time
        // for every hop, so without this the window filled with duplicates of one instant and
        // makeColumnAt() could read an arbitrary old one (a held line) instead of the newest.
        auto same = std::lower_bound (recentFrames.begin(), recentFrames.end(), frame.time,
                                      [] (const RecentFrame& f, double t) { return f.time < t; });
        if (same != recentFrames.end() && std::abs (same->time - frame.time) <= 1.0e-9)
            *same = std::move (frame);
        else
            recentFrames.insert (same, std::move (frame));   // keeps the window sorted
        frame = RecentFrame {};
        have = false;
    };

    for (const auto& l : lines)
    {
        // The tap publishes a zero-amplitude time marker for a frame with no
        // partials. Its TIME is real content time and must always advance the column
        // grid's limit: dropping it in normal playback froze the grid through silence
        // (a sound after a pause then appeared seconds late while the grid climbed the
        // gap one column step at a time). The marker updates the time only;
        // it is not stored as a trace frame unless a seek needs the re-anchor.
        if (l.key == 0 && l.hz <= 0.0f && l.amp <= 0.0f)
        {
            if (have)
                flush();
            newestFrameTime = l.time;
            haveNewestFrame = true;
            if (! keepEmptyFrames)
            {
                // The same content time re-measured with no partials: the newest measurement
                // at that time wins, so the trace ends at the stop instead of holding the
                // line an older frame at the same time carried.
                auto same = std::lower_bound (recentFrames.begin(), recentFrames.end(), l.time,
                                              [] (const RecentFrame& f, double t)
                                              { return f.time < t; });
                if (same != recentFrames.end() && std::abs (same->time - l.time) <= 1.0e-9)
                    same->lines.clear();
                continue;
            }
        }

        if (! have)
        {
            have = true;
            frameTime = l.time;
            frame.time = frameTime;
        }
        else if (std::abs (l.time - frameTime) > 1.0e-12)
        {
            flush();
            have = true;
            frameTime = l.time;
            frame.time = frameTime;
        }

        if (l.amp > 0.0f && l.hz > 0.0f)
            frame.lines.push_back (ss::PartialFrameLine { l.key, l.hz, l.amp, l.dying });
    }
    flush();

    // makeColumnAt requires recentFrames sorted ASCENDING by time. Forward
    // batches are already ascending; reverse batches arrive descending, so sort the merged
    // set every tick (<= 256 frames, trivial at 60 Hz) and keep that contract.
    std::sort (recentFrames.begin(), recentFrames.end(),
               [] (const RecentFrame& a, const RecentFrame& b) { return a.time < b.time; });

    // Keep a ~1 s content-time window AROUND the newest time actually received, dropping
    // from whichever end is stale (in reverse that is the back/upper end).
    while (recentFrames.size() > 2)
    {
        if (recentFrames.front().time < newestFrameTime - 1.0)
            recentFrames.pop_front();
        else if (recentFrames.back().time > newestFrameTime + 1.0)
            recentFrames.pop_back();
        else
            break;
    }

    // The cap bounds memory if frames arrive fast; drop the end farther from the newest time,
    // so the newest frame is never the one thrown away.
    while ((int) recentFrames.size() > 256)
    {
        const double dFront = std::abs (recentFrames.front().time - newestFrameTime);
        const double dBack  = std::abs (recentFrames.back().time - newestFrameTime);
        if (dFront >= dBack)
            recentFrames.pop_front();
        else
            recentFrames.pop_back();
    }

    markFrameJumps();
}

// Mark, per frame, the identities whose renderFreq jumped from the previous frame in
// time. This is the display's only authoritative discontinuity signal: the engine's
// own path, not a row heuristic. A real glide (a fast vibrato or a rapid sweep) moves
// a small amount per hop; a seed/refractor detune change, a death pitch freeze, a
// tracker re-match or a ghost-plan step is one large hop-to-hop jump.
void UiSpectrograph::markFrameJumps()
{
    for (auto& f : recentFrames)
        f.jumpKeys.clear();
    for (size_t i = 1; i < recentFrames.size(); ++i)
    {
        const auto& prev = recentFrames[i - 1].lines;
        auto& cur = recentFrames[i].lines;
        size_t a = 0, b = 0;
        while (a < prev.size() && b < cur.size())
        {
            if (prev[a].key < cur[b].key) { ++a; continue; }
            if (cur[b].key < prev[a].key) { ++b; continue; }
            const float hzPrev = prev[a].hz;
            const float hz = cur[b].hz;
            if (hzPrev > 0.0f && hz > 0.0f
                && std::abs (std::log2 ((double) hz / (double) hzPrev)) > kFrameJumpOct)
                recentFrames[i].jumpKeys.push_back (cur[b].key);
            ++a;
            ++b;
        }
    }
}

// Build the display column at a content time by interpolating the recent
// hop-rate frames. Same identity in the two bracketing frames -> linear hz/amp; a frame
// edge holds the nearest value; a >4-octave jump is not interpolated across.
// A line whose engine identity jumped between the previously stored column and this
// content time is flagged breakBefore, so the connector entering it is not drawn.
UiSpectrograph::DisplayColumn UiSpectrograph::makeColumnAt (double time, double previousTime,
                                                            bool havePrevious)
{
    if (recentFrames.empty())
        return makeColumn (lastView);

    // Collect the identity keys whose engine path jumped inside this column interval.
    // A jump flag on a frame means the step from its predecessor INTO that frame, so a
    // frame exactly on the previous column's time is already part of the old column.
    std::vector<uint64_t> intervalJumps;
    if (havePrevious)
    {
        const double lo = juce::jmin (time, previousTime);
        const double hi = juce::jmax (time, previousTime);
        for (const auto& f : recentFrames)
            if (f.time > lo + 1.0e-9 && f.time <= hi + 1.0e-9)
                intervalJumps.insert (intervalJumps.end(), f.jumpKeys.begin(), f.jumpKeys.end());
        std::sort (intervalJumps.begin(), intervalJumps.end());
        intervalJumps.erase (std::unique (intervalJumps.begin(), intervalJumps.end()),
                             intervalJumps.end());
    }
    auto jumped = [&] (uint64_t key)
    {
        return std::binary_search (intervalJumps.begin(), intervalJumps.end(), key);
    };

    // No data at this content time: the tap has already sent a newer (empty) frame marker,
    // or the column is before the oldest received frame in reverse. Returning an EMPTY column
    // is what ends a trace at the engine's death time; holding the newest non-empty frame
    // here redrew the last live partial forever after the sound had stopped. A column is a
    // time INTERVAL, though, so the newest stored frame may still be drawn if it lies within
    // this column's content step (a transient shorter than one coarse 0.25x column).
    const double hold = std::abs (columnStep);
    if (time > recentFrames.back().time + hold || time < recentFrames.front().time - hold)
    {
        DisplayColumn empty;
        empty.time = time;
        return empty;   // no lines: nothing was measured in this column's interval
    }
    if (time > recentFrames.back().time || time < recentFrames.front().time)
    {
        const RecentFrame& f = (time > recentFrames.back().time) ? recentFrames.back()
                                                                 : recentFrames.front();
        DisplayColumn held;
        held.time = time;
        for (const auto& l : f.lines)
            if (l.amp > 1.0e-6f && l.hz > 0.0f)
                held.lines.push_back (DisplayLine { l.hz, l.amp, l.key, l.dying, jumped (l.key) });
        std::sort (held.lines.begin(), held.lines.end(),
                   [] (const DisplayLine& a, const DisplayLine& b) { return a.hz < b.hz; });
        buildColumnIndex (held);
        return held;
    }

    const RecentFrame* lo = &recentFrames.front();
    const RecentFrame* hi = lo;
    for (const auto& f : recentFrames)
    {
        if (f.time <= time) { lo = &f; hi = &f; }
        else                { hi = &f; break; }
    }

    const double t0 = lo->time;
    const double t1 = hi->time;
    const double u = (t1 > t0) ? juce::jlimit (0.0, 1.0, (time - t0) / (t1 - t0)) : 0.0;

    auto findIn = [] (const RecentFrame& f, uint64_t key) -> const ss::PartialFrameLine*
    {
        auto it = std::lower_bound (f.lines.begin(), f.lines.end(), key,
                                    [] (const ss::PartialFrameLine& l, uint64_t k)
                                    { return l.key < k; });
        return (it != f.lines.end() && it->key == key) ? &*it : nullptr;
    };

    DisplayColumn column;
    auto addLine = [&] (float hz, float amp, uint64_t key, bool dying)
    {
        if (amp <= 1.0e-6f || hz <= 0.0f)
            return;
        column.lines.push_back (DisplayLine { hz, amp, key, dying, jumped (key) });
    };

    for (const auto& a : lo->lines)
    {
        const ss::PartialFrameLine* b = (hi != lo) ? findIn (*hi, a.key) : nullptr;
        if (b != nullptr)
        {
            const double gap = std::abs (std::log2 (juce::jmax (1.0e-3f, b->hz)
                                                   / juce::jmax (1.0e-3f, a.hz)));
            // A dying line keeps the constant pitch the engine freezes at death. Interpolating
            // to it from the last live glide value would draw a ramp the audio does not have,
            // so step (nearest endpoint) at the live->dying boundary instead.
            if (gap <= kMaxConnectOct && ! a.dying && ! b->dying)
            {
                const float hz = (float) ((double) a.hz + u * ((double) b->hz - (double) a.hz));
                const float amp = (float) ((double) a.amp + u * ((double) b->amp - (double) a.amp));
                addLine (hz, amp, a.key, false);
            }
            else if (gap <= kMaxConnectOct)
            {
                const auto& src = (u < 0.5) ? a : *b;
                const float amp = (float) ((double) a.amp + u * ((double) b->amp - (double) a.amp));
                addLine (src.hz, amp, a.key, a.dying || b->dying);
            }
            else
            {
                const auto& src = (u < 0.5) ? a : *b;
                addLine (src.hz, src.amp, a.key, src.dying);
            }
        }
        else
        {
            // Present in the older frame, absent in the newer one: the partial's trace ENDS
            // here. Interpolate its level to zero at `hi` (the death frame) instead of holding
            // it at the older level across the whole interval, so the last column with a
            // visible line is the engine's death column. When hi == lo there is no newer
            // measurement and u == 0, so a single-frame window keeps its measured level.
            const float amp = (float) ((double) a.amp * (1.0 - u));
            addLine (a.hz, amp, a.key, a.dying);
        }
    }

    // Births in the newer frame: start the trace at the column where the birth is
    // already more than halfway across the interval (never before it was measured).
    if (hi != lo)
        for (const auto& b : hi->lines)
        {
            if (findIn (*lo, b.key) != nullptr || u < 0.5)
                continue;
            addLine (b.hz, b.amp, b.key, b.dying);
        }

    std::sort (column.lines.begin(), column.lines.end(),
               [] (const DisplayLine& a, const DisplayLine& b) { return a.hz < b.hz; });
    buildColumnIndex (column);
    return column;
}

// Keep the drawn-row test seams in step with the newest column. The engine view
// (20 Hz) supplies the (channel, slot, birth) order the tests index; the actual row comes
// from the interpolated column that was just drawn.
void UiSpectrograph::updateLastDrawn (const DisplayColumn& newest)
{
    lastRow.assign (lastView.channels.size(), {});
    lastHz.assign (lastView.channels.size(), {});
    for (size_t c = 0; c < lastView.channels.size(); ++c)
    {
        const auto& parts = lastView.channels[c].partials;
        lastRow[c].assign (parts.size(), -1);
        lastHz[c].assign (parts.size(), 0.0f);
        for (size_t i = 0; i < parts.size(); ++i)
        {
            const uint64_t key = ss::partialKey ((int) c, parts[i].slot, parts[i].birth);
            auto it = std::lower_bound (newest.byId.begin(), newest.byId.end(), key,
                                        [] (const IdEntry& e, uint64_t k) { return e.key < k; });
            if (it == newest.byId.end() || it->key != key)
                continue;
            const auto& l = newest.lines[(size_t) it->index];
            lastHz[c][i] = l.hz;
            if (l.amp > 1.0e-7f && l.hz > 0.0f)
                lastRow[c][i] = rowForHz ((double) l.hz);
        }
    }
}

float UiSpectrograph::bandHalfWidthRows (double hz, int height) const
{
    // Axis-agnostic display bandwidth: evaluate the mapping at hz +/- half
    // the absolute bandwidth and use the row difference. b = 0 gives the same log
    // result as the formula.
    if (hz <= 0.0 || height <= 1)
        return kHalfWidthMin;
    const float yHi = rowForHzFloat (hz + 0.5 * kBandwidthHz);
    const float yLo = rowForHzFloat (juce::jmax (kFMin, hz - 0.5 * kBandwidthHz));
    if (yHi < 0.0f || yLo < 0.0f)
        return kHalfWidthMin;
    return juce::jlimit (kHalfWidthMin, kHalfWidthMax, 0.5f * std::abs (yHi - yLo));
}

float UiSpectrograph::rowForHzFloat (double hz) const
{
    const int h = juce::jmax (1, trailH > 0 ? trailH : plotBounds.getHeight());
    if (hz <= 0.0)
        return -1.0f;
    const double fMax = topHz (lastView);
    const double t = axisNorm (hz, kFMin, fMax, axisBlend);
    return juce::jlimit (0.0f, (float) (h - 1),
                         (1.0f - (float) juce::jlimit (0.0, 1.0, t)) * (float) (h - 1));
}

int UiSpectrograph::rowForHz (double hz) const
{
    const float y = rowForHzFloat (hz);
    if (y < 0.0f)
        return -1;
    const int h = juce::jmax (1, trailH > 0 ? trailH : plotBounds.getHeight());
    return juce::jlimit (0, h - 1, juce::roundToInt (y));
}

void UiSpectrograph::fillTrail (const ss::SpectrumView& view)
{
    // Only used before the first tick: every column starts from the current frame.
    // If the hop-rate tap already has frames, use the newest one (the engine view may
    // lag it by up to 50 ms); otherwise fall back to the view.
    DisplayColumn column;
    columnStep = 1.0 / kDataTickHz;
    if (haveNewestFrame || ! recentFrames.empty())
    {
        // The newest received time may be a zero-amplitude marker (the reset/latency
        // warm-up publishes frame times with no lines). Anchor on it anyway: anchoring on 0
        // would leave the grid a fixed offset behind the host/content time forever, because
        // both then advance at the same rate.
        lastColumnTime = haveNewestFrame ? newestFrameTime : recentFrames.back().time;
        lastContentTime = lastColumnTime;
        column = makeColumnAt (lastColumnTime, lastColumnTime, false);
    }
    else
    {
        lastColumnTime = 0.0;
        lastContentTime = 0.0;
        column = makeColumn (view);
    }
    column.time = lastColumnTime;
    // A fresh head is anchored on the newest received tap time, so the stall clock restarts.
    haveTapTime = haveNewestFrame;
    lastTapTime = haveNewestFrame ? newestFrameTime : 0.0;
    tapStallSeconds = 0.0;
    tapStalled = false;

    history.clear();
    history.insert (history.begin(), (size_t) juce::jmax (1, trailW), column);

    juce::Graphics g (trail);
    g.fillAll (trailBase());
    drawHistoryRange (g, 0, (int) history.size(), trailH);
    trailDirty = false;
    rerenderNext = -1;
    trailValid = true;
    updateLastDrawn (column);
}

void UiSpectrograph::scrollAndPush (int steps, double stepContent, double contentLimit)
{
    // Advance the content-time column grid by one uniform SIGNED step per
    // column. Every column is sampled from the hop-rate frames at ITS content time, so
    // consecutive columns differ by the true motion. In reverse the stored times decrease.
    // If the tap has not reached a column's time yet (the display is ahead of the drained
    // batches in the direction of travel), the column holds the last content time; that is
    // the honest clamped/stalled case, never an extrapolation.
    if (trailW <= 1 || trailH <= 0)
        return;
    steps = juce::jlimit (0, juce::jmax (0, trailW), steps);
    if (steps <= 0)
        return;
    if (! std::isfinite (stepContent))
        stepContent = 0.0;
    if (! std::isfinite (contentLimit))
        contentLimit = lastColumnTime;
    columnStep = stepContent;   // one column's content interval (signed)
    // Directional stall resync: skip past a tap that jumped farther than the replay window,
    // on whichever side that is for the sign of travel. Anchor exactly on the newest content:
    // leaving a fixed window behind it would never close (both sides then advance at the same
    // rate) and the drawn head would stay offset from the data.
    if (stepContent > 0.0)
    {
        if (contentLimit - lastColumnTime > kMaxContentLag)
            lastColumnTime = contentLimit;
    }
    else if (stepContent < 0.0)
    {
        if (lastColumnTime - contentLimit > kMaxContentLag)
            lastColumnTime = contentLimit;
    }

    double previousColumnTime = lastColumnTime;
    bool havePreviousColumn = ! history.empty();
    for (int k = 0; k < steps; ++k)
    {
        // The uniform grid advances by one estimated step per column,
        // and only when the tap has delivered that much content; otherwise the column
        // holds the last content time (the honest clamped case, never extrapolated).
        // The tap's empty-frame TIME markers now keep the grid advancing
        // through silence, so a sound after a pause is current instead of seconds late.
        const bool haveNext = stepContent > 0.0
                                ? (lastColumnTime + stepContent <= contentLimit)
                                : stepContent < 0.0
                                ? (lastColumnTime + stepContent >= contentLimit)
                                : false;
        if (haveNext)
            lastColumnTime += stepContent;
        // else: no data yet for the next step -> hold this column's content time.

        DisplayColumn column = makeColumnAt (lastColumnTime, previousColumnTime,
                                             havePreviousColumn);
        column.time = lastColumnTime;

        trail.moveImageSection (0, 0, 1, 0, trailW - 1, trailH);
        history.push_back (std::move (column));
        while ((int) history.size() > trailW)
            history.pop_front();
        ++pushedColumns;
        previousColumnTime = lastColumnTime;
        havePreviousColumn = true;
    }

    // See pushColumn: a running sliced pass scrolls with the image and
    // finishes once the last not-yet-redone column has left the strip.
    if (trailDirty)
    {
        rerenderNext -= steps;
        if (rerenderNext < 0)
        {
            trailDirty = false;
            rerenderNext = -1;
        }
    }

    // The snapshot fixture feeds thousands of columns; the
    // final image is rendered once by repaintTrail(), so skip the per-step tail
    // rasterisation while bulk-feeding. The stored columns are identical either way.
    if (! bulkFeed)
    {
        const int tail = juce::jmin (steps + 3, trailW);
        juce::Graphics g (trail);
        drawHistoryRange (g, trailW - tail, tail, trailH);
    }
    if (! history.empty())
        updateLastDrawn (history.back());
}

void UiSpectrograph::repaintTrail()
{
    // Exact synchronous history rasterisation (snapshot fixture). The jump-break
    // probe counts the seams this one pass skips.
    jumpBreaksSkipped = 0;
    rerenderHistory();
}

// A display change requests ONE pending re-render. If a pass is already
// running, resetting to the newest column coalesces the new value into that same
// pass; the next ticks repaint from the right with the latest display state.
void UiSpectrograph::requestRerender()
{
    trailDirty = true;
    rerenderNext = trailW > 0 ? trailW - 1 : -1;
    resizeDirty = false;
}

int UiSpectrograph::getPendingRerenderColumns() const noexcept
{
    if (! trailDirty || trailW <= 0)
        return 0;
    return juce::jlimit (0, trailW, rerenderNext + 1);
}

// Redraw the not-yet-done columns from the newest end until the fixed budget is
// spent. The already-redone (right) columns show the new display state, the rest
// keep the previous image; each column fills its own pixels so there is no wipe.
bool UiSpectrograph::slicePendingRerender (double budgetMs)
{
    if (! trailDirty || ! trail.isValid() || trailH <= 0 || trailW <= 0
        || history.empty())
    {
        trailDirty = false;
        rerenderNext = -1;
        return true;
    }

    rerenderNext = juce::jmin (rerenderNext, (int) history.size() - 1);
    if (rerenderNext < 0)
        rerenderNext = (int) history.size() - 1;

    const double start = juce::Time::getMillisecondCounterHiRes();
    juce::Graphics g (trail);
    while (rerenderNext >= 0)
    {
        const int x = rerenderNext;
        const DisplayColumn* prev  = x > 0     ? &history[(size_t) x - 1] : nullptr;
        const DisplayColumn* next  = x + 1 < (int) history.size()
                                          ? &history[(size_t) x + 1] : nullptr;
        const DisplayColumn* prev2 = x > 1     ? &history[(size_t) x - 2] : nullptr;
        const DisplayColumn* next2 = x + 2 < (int) history.size()
                                          ? &history[(size_t) x + 2] : nullptr;
        drawColumn (g, x, 1, trailH, history[(size_t) x], prev, next, prev2, next2);
        --rerenderNext;
        if (juce::Time::getMillisecondCounterHiRes() - start >= budgetMs)
            break;
    }

    if (rerenderNext < 0)
    {
        trailDirty = false;
        resizeDirty = false;
        return true;
    }
    return false;
}

bool UiSpectrograph::runRerenderSlice (double budgetMs)
{
    return slicePendingRerender (budgetMs);
}

void UiSpectrograph::flushPendingRerender()
{
    if (trailDirty)
        rerenderHistory();
}

void UiSpectrograph::rerenderHistory()
{
    // Display-parameter changes recolour the EXISTING
    // history from its stored per-column data; columns are never refilled
    // from the newest frame, so the old time span survives.
    if (! trail.isValid() || trailH <= 0)
    {
        trailDirty = false;
        rerenderNext = -1;
        return;
    }
    juce::Graphics g (trail);
    g.fillAll (trailBase());
    drawHistoryRange (g, 0, (int) history.size(), trailH);
    trailDirty = false;
    rerenderNext = -1;
    resizeDirty = false;
}
