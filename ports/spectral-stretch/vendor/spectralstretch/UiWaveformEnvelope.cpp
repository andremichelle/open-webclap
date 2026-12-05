#include "UiWaveform.h"
#include "PluginProcessor.h"
#include "UiLookAndFeel.h"

#include <algorithm>
#include <cmath>

// UiWaveformEnvelope — the data half of UiWaveform: sub-column
// envelope sampling (decimated buckets for the whole buffer, the live
// 60 Hz history copy for the adaptive Follow window), the per-column
// dry/wet/overlap split, and the antialiased envelope Paths. Kept in its own
// translation unit so UiWaveform.cpp stays the paint/state half.

namespace
{
    // Legibility: the body is filled solid and every band is at
    // least kMinBandPixels tall. The old 2-px outline is gone: it doubled a
    // dense trace to 4+ px and made the full-buffer waveform unreadable. The
    // A / B / Difference overlap regions keep their defined colours.
    constexpr float kMinBandPixels = 2.0f;

    float clampSample (float v) { return juce::jlimit (-1.0f, 1.0f, v); }

    // One column boundary's dry/wet bands, in component y (top <= bottom).
    struct Bands
    {
        bool hasA = false, hasB = false;
        float aTop = 0.0f, aBot = 0.0f, bTop = 0.0f, bBot = 0.0f;
    };

    struct Region { bool valid = false; float top = 0.0f, bot = 0.0f; };

    // The three disjoint draw regions of one column: dry only, wet only, and
    // their true overlap (the Difference blend).
    struct Regions
    {
        Region aOnly[2];
        Region bOnly[2];
        Region mix;
    };

    void addRegion (juce::Path& path, const Region& l, const Region& r, float x0, float x1)
    {
        if (! l.valid && ! r.valid)
            return;
        // One-sided boundaries repeat the other side's interval, so no 1-px gap
        // is ever left where a region ends inside a column.
        const float top0 = l.valid ? l.top : r.top;
        const float bot0 = l.valid ? l.bot : r.bot;
        const float top1 = r.valid ? r.top : l.top;
        const float bot1 = r.valid ? r.bot : l.bot;
        path.startNewSubPath (x0, top0);
        path.lineTo (x1, top1);
        path.lineTo (x1, bot1);
        path.lineTo (x0, bot0);
        path.closeSubPath();
    }

    void splitBands (const Bands& b, Regions& out)
    {
        if (b.hasA)
        {
            Region a { true, b.aTop, b.aBot };
            if (b.hasB)
            {
                const float mixTop = juce::jmax (b.aTop, b.bTop);
                const float mixBot = juce::jmin (b.aBot, b.bBot);
                if (mixBot > mixTop)
                {
                    out.mix = { true, mixTop, mixBot };
                    const float above = juce::jmin (b.aBot, mixTop);
                    if (above > b.aTop)
                        out.aOnly[0] = { true, b.aTop, above };
                    const float below = juce::jmax (b.aTop, mixBot);
                    if (b.aBot > below)
                        out.aOnly[1] = { true, below, b.aBot };
                    return;
                }
            }
            out.aOnly[0] = a;
            return;
        }
        if (b.hasB)
            out.bOnly[0] = { true, b.bTop, b.bBot };
    }

    void splitWetBands (const Bands& b, Regions& out)
    {
        // Wet-only remainder when the dry body does not cover the wet body.
        if (! b.hasB)
            return;
        if (! b.hasA)
        {
            out.bOnly[0] = { true, b.bTop, b.bBot };
            return;
        }
        const float mixTop = juce::jmax (b.aTop, b.bTop);
        const float mixBot = juce::jmin (b.aBot, b.bBot);
        if (mixBot <= mixTop)
        {
            out.bOnly[0] = { true, b.bTop, b.bBot };
            return;
        }
        const float above = juce::jmin (b.bBot, mixTop);
        if (above > b.bTop)
            out.bOnly[0] = { true, b.bTop, above };
        const float below = juce::jmax (b.bTop, mixBot);
        if (b.bBot > below)
            out.bOnly[1] = { true, below, b.bBot };
    }
}

UiWaveform::Envelope UiWaveform::envelopeAt (double pos, bool wet) const
{
    Envelope e;
    if (pos < 0.0)
        return e;

    // Follow uses the high-resolution ring: interpolate between samples.
    if (followPlayhead)
    {
        // A comes from the engine's REAL 30 s history around
        // the playhead. That copy is now refreshed at 60 Hz in the
        // SAME lock as readPos (liveFollowMono), so it always covers the live
        // window and is aligned with the drawn playhead. The 20 Hz snapshot copy
        // remains a fallback for a headless paint before any tick.
        // The wet (B) gets the same live treatment from the lock-free
        // wet ring (liveFollowWet). B is only generated up to the playhead, so
        // the ring copy marks not-yet-rendered positions as NaN and they read
        // as absent, never as silence.
        const auto sampleCopy = [&] (const std::vector<float>& mono, int64_t start,
                                     bool nanMeansMissing) -> bool
        {
            if (mono.empty())
                return false;
            const double rel = pos - (double) start;
            if (rel < 0.0 || rel > (double) (mono.size() - 1))
                return false;
            const int64_t i0 = (int64_t) std::floor (rel);
            const int64_t i1 = juce::jmin (i0 + 1, (int64_t) mono.size() - 1);
            const float f = (float) (rel - (double) i0);
            const auto get = [&] (int64_t i, float& v)
            {
                v = mono[(size_t) i];
                return ! (nanMeansMissing && std::isnan (v));
            };
            float v0 = 0.0f, v1 = 0.0f;
            const bool ok0 = get (i0, v0);
            const bool ok1 = get (i1, v1);
            if (ok0 && ok1) { e.lo = e.hi = v0 + f * (v1 - v0); e.has = true; }
            else if (ok0)   { e.lo = e.hi = v0; e.has = true; }
            else if (ok1)   { e.lo = e.hi = v1; e.has = true; }
            return e.has;
        };

        if (! wet)
        {
            if (sampleCopy (liveFollowMono, liveFollowStart, false))
                return e;
            if (sampleCopy (snap.followMono, snap.followStart, false))
                return e;
            // Outside both copies (only possible at the buffer edges): fall back
            // to the high-resolution ring below.
        }
        else
        {
            if (sampleCopy (liveFollowWet, liveFollowStart, true))
                return e;
            // The 20 Hz snapshot's wet ring is a headless/edge fallback only; it
            // is stale by up to three display frames, so it never defines the
            // live trace on its own.
        }

        const auto& data = wet ? snap.hiWet : snap.hiIn;
        const auto& tags = wet ? snap.hiWetTag : snap.hiInTag;
        if (data.empty() || tags.empty())
            return e;

        const int64_t i0 = (int64_t) std::floor (pos);
        const int64_t i1 = i0 + 1;
        const float f = (float) (pos - (double) i0);
        const auto sample = [&] (int64_t i, float& v)
        {
            const int idx = (int) (i & (int64_t) (ss::UiWaveHistory::kHiRes - 1));
            if ((size_t) idx < tags.size() && tags[(size_t) idx] == i)
            {
                v = data[(size_t) idx];
                return true;
            }
            return false;
        };
        float v0 = 0.0f, v1 = 0.0f;
        const bool ok0 = sample (i0, v0);
        const bool ok1 = sample (i1, v1);
        if (ok0 && ok1) { e.lo = e.hi = v0 + f * (v1 - v0); e.has = true; }
        else if (ok0)   { e.lo = e.hi = v0; e.has = true; }
        else if (ok1)   { e.lo = e.hi = v1; e.has = true; }
        return e;
    }

    // Whole buffer: interpolate between the two bucket envelope centres that
    // bracket this position (sub-column interpolation between buckets).
    const auto& mins = wet ? snap.wetMin : snap.inMin;
    const auto& maxs = wet ? snap.wetMax : snap.inMax;
    const auto& starts = wet ? snap.wetStart : snap.inStart;
    if (mins.empty() || starts.empty())
        return e;

    const double B = (double) juce::jmax (1, snap.bucketSize);
    const double bf = pos / B;
    const int64_t b = (int64_t) std::floor (bf);
    const double frac = bf - (double) b;   // 0..1 across bucket b (centre at 0.5)

    int64_t b0 = 0, b1 = 0;
    double w = 0.0;
    if (frac >= 0.5) { b0 = b; b1 = b + 1; w = frac - 0.5; }
    else             { b0 = b - 1; b1 = b; w = frac + 0.5; }

    const auto at = [&] (int64_t bb, float& lo, float& hi)
    {
        const int idx = (int) (bb % (int64_t) juce::jmax (1, snap.bucketCount));
        if ((size_t) idx >= starts.size() || starts[(size_t) idx] != bb)
            return false;
        lo = mins[(size_t) idx];
        hi = maxs[(size_t) idx];
        return true;
    };

    float lo0 = 0.0f, hi0 = 0.0f, lo1 = 0.0f, hi1 = 0.0f;
    const bool ok0 = at (b0, lo0, hi0);
    const bool ok1 = at (b1, lo1, hi1);
    if (ok0 && ok1)
    {
        e.lo = (float) ((double) lo0 + w * ((double) lo1 - (double) lo0));
        e.hi = (float) ((double) hi0 + w * ((double) hi1 - (double) hi0));
        e.has = true;
    }
    else if (ok0) { e.lo = lo0; e.hi = hi0; e.has = true; }
    else if (ok1) { e.lo = lo1; e.hi = hi1; e.has = true; }
    return e;
}

void UiWaveform::bandToPixels (const Envelope& env, float& top, float& bottom) const
{
    const float halfH = (float) plotBounds.getHeight() * 0.5f;
    const float midY = (float) plotBounds.getCentreY();
    top = midY - clampSample (env.hi) * halfH;
    bottom = midY - clampSample (env.lo) * halfH;
    // Minimum band height: a flat/quiet band used to be a 1-px
    // hairline; give every band at least 2 px so the filled trace is always at
    // least two rows thick.
    if (bottom - top < kMinBandPixels)
        bottom = top + kMinBandPixels;
}

void UiWaveform::storeColumn (int px, const Envelope& a, const Envelope& b)
{
    if (px < 0 || (size_t) px >= kind.size())
        return;
    kind[(size_t) px] = (uint8_t) ((a.has && b.has) ? 3 : a.has ? 1 : b.has ? 2 : 0);
    columnA[(size_t) px] = a.has ? 1 : 0;
    columnB[(size_t) px] = b.has ? 1 : 0;
    aLo[(size_t) px] = clampSample (a.lo);
    aHi[(size_t) px] = clampSample (a.hi);
    bLo[(size_t) px] = clampSample (b.lo);
    bHi[(size_t) px] = clampSample (b.hi);
}

void UiWaveform::computeColumns()
{
    const int w = juce::jmax (0, plotBounds.getWidth());
    const size_t n = (size_t) w;
    kind.assign (n, 0);
    columnA.assign (n, 0);
    columnB.assign (n, 0);
    aLo.assign (n, 0.0f); aHi.assign (n, 0.0f);
    bLo.assign (n, 0.0f); bHi.assign (n, 0.0f);
    topY.assign (n, 0.0f); botY.assign (n, 0.0f);
    aTopB.assign (n + 1, 0.0f); aBotB.assign (n + 1, 0.0f);
    bTopB.assign (n + 1, 0.0f); bBotB.assign (n + 1, 0.0f);
    aHasB.assign (n + 1, 0);
    bHasB.assign (n + 1, 0);
    playheadX = plotBounds.getX();
    if (w <= 0 || plotBounds.getHeight() <= 0)
        return;

    const int64_t written = juce::jmax<int64_t> (0, playWriteCount);

    double start = 0.0;
    double span = 1.0;
    if (followPlayhead)
    {
        int64_t len = juce::jmax<int64_t> (1, followSamples);
        if (written < len)
            len = juce::jmax<int64_t> (1, written);
        const double maxStart = (double) juce::jmax<int64_t> (0, written - len);
        start = juce::jlimit (0.0, maxStart, playReadPos - 0.5 * (double) len);
        span = (double) len;
    }
    else if (usedSamples > 0)
    {
        // Full-buffer scrolling used to map [written - used,
        // written) continuously, so every 20 Hz frame moved the whole trace by
        // a fraction of a pixel and the bucket-interpolation weights flipped —
        // the visible "spasm". Quantise the window to a whole-column grid
        // anchored at the buffer head: one column is `perColumn = used / w`
        // samples, the head advances in steps of one column, so consecutive
        // frames are the SAME picture until a column boundary is crossed and
        // then translate by exactly one column. Monotone, no sub-pixel wobble.
        // The span is kept a few buckets short of the decimated ring (the
        // 4096 buckets): the head may sit up to one column behind `written`, and
        // without the margin the oldest columns would fall out of the ring
        // between moves (a tiny, but measurable, left-edge flicker).
        const int64_t bucket = juce::jmax<int64_t> (1, snap.bucketSize);
        const int64_t ringSpan = (int64_t) (ss::UiWaveHistory::kBuckets - 8) * bucket;
        const int64_t maxSpan = juce::jmin<int64_t> (juce::jmax<int64_t> (1, usedSamples), ringSpan);
        const int64_t perColumn = juce::jmax<int64_t> (1, maxSpan / (int64_t) juce::jmax (1, w));
        const int64_t head = (written / perColumn) * perColumn;   // monotone in written
        span = (double) (perColumn * (int64_t) w);
        start = (double) head - span;
        if (start < 0.0)
        {
            // Warming up (less than one full window): keep the whole available
            // history mapped to the width, exactly as before.
            start = 0.0;
            span = (double) usedSamples;
        }
    }

    mapStart = start;
    mapSpan = span;
    mapWidth = w;

    // ---- envelope edges at every column BOUNDARY (sub-column interpolation).
    for (int i = 0; i <= w; ++i)
    {
        const double pos = start + span * (double) i / (double) w;
        const Envelope a = envelopeAt (pos, false);
        const Envelope b = envelopeAt (pos, true);
        if (a.has)
        {
            aHasB[(size_t) i] = 1;
            bandToPixels (a, aTopB[(size_t) i], aBotB[(size_t) i]);
        }
        if (b.has)
        {
            bHasB[(size_t) i] = 1;
            bandToPixels (b, bTopB[(size_t) i], bBotB[(size_t) i]);
        }
    }

    // ---- per-column metadata (kind, envelope, drawn extent).
    const float halfH = (float) plotBounds.getHeight() * 0.5f;
    const float midY = (float) plotBounds.getCentreY();
    for (int px = 0; px < w; ++px)
    {
        const size_t l = (size_t) px, r = (size_t) px + 1;
        Envelope a, b;
        if (aHasB[l] != 0 || aHasB[r] != 0)
        {
            a.has = true;
            float lo = 1.0e9f, hi = -1.0e9f;
            const auto take = [&] (size_t i)
            {
                if (aHasB[i] == 0) return;
                hi = juce::jmax (hi, (midY - aTopB[i]) / halfH);
                lo = juce::jmin (lo, (midY - aBotB[i]) / halfH);
            };
            take (l); take (r);
            a.lo = lo; a.hi = hi;
        }
        if (bHasB[l] != 0 || bHasB[r] != 0)
        {
            b.has = true;
            float lo = 1.0e9f, hi = -1.0e9f;
            const auto take = [&] (size_t i)
            {
                if (bHasB[i] == 0) return;
                hi = juce::jmax (hi, (midY - bTopB[i]) / halfH);
                lo = juce::jmin (lo, (midY - bBotB[i]) / halfH);
            };
            take (l); take (r);
            b.lo = lo; b.hi = hi;
        }
        storeColumn (px, a, b);

        float top = 1.0e9f, bot = -1.0e9f;
        if (aHasB[l] != 0) { top = juce::jmin (top, aTopB[l]); bot = juce::jmax (bot, aBotB[l]); }
        if (aHasB[r] != 0) { top = juce::jmin (top, aTopB[r]); bot = juce::jmax (bot, aBotB[r]); }
        if (bHasB[l] != 0) { top = juce::jmin (top, bTopB[l]); bot = juce::jmax (bot, bBotB[l]); }
        if (bHasB[r] != 0) { top = juce::jmin (top, bTopB[r]); bot = juce::jmax (bot, bBotB[r]); }
        topY[(size_t) px] = top;
        botY[(size_t) px] = bot;
    }

    // ---- playhead x (same fraction as the readout). The cursor is
    // always white, so there is no contrast decision here any more.
    const double f = span > 0.0 ? juce::jlimit (0.0, 1.0, (playReadPos - start) / span) : 0.0;
    playheadX = plotBounds.getX() + juce::roundToInt (f * (double) juce::jmax (1, w - 1));

    // Keep the readout on the 60 Hz playhead too (the buffer-relative clamp
    // is the same one refresh() uses at 20 Hz).
    const double fs = snap.sampleRate > 0.0 ? snap.sampleRate : 48000.0;
    if (capacitySamples > 0)
    {
        const int64_t bufferStart = juce::jmax<int64_t> (0, playWriteCount - capacitySamples);
        playheadSeconds = juce::jlimit (0.0, capacitySeconds,
                                        (playReadPos - (double) bufferStart) / fs);
    }
    timeText = "t " + juce::String (playheadSeconds, 2) + " s / "
             + juce::String (capacitySeconds, 2) + " s";
}

void UiWaveform::drawEnvelopes (juce::Graphics& g) const
{
    const auto plot = plotBounds;
    const int w = plot.getWidth();
    if (w <= 0)
        return;

    // Filled solid body only. Every band is at least 2 px tall, so
    // the old 2-px outline is gone (it doubled the trace to 4+ px and made the
    // full-buffer waveform unreadable). Dry-only / wet-only / Difference overlap
    // keep their defined colours.
    juce::Graphics::ScopedSaveState clip (g);
    g.reduceClipRegion (plot);

    juce::Path pathA, pathB, pathMix;
    for (int px = 0; px < w; ++px)
    {
        const size_t l = (size_t) px, r = (size_t) px + 1;
        Bands b0, b1;
        b0.hasA = aHasB[l] != 0; b0.aTop = aTopB[l]; b0.aBot = aBotB[l];
        b0.hasB = bHasB[l] != 0; b0.bTop = bTopB[l]; b0.bBot = bBotB[l];
        b1.hasA = aHasB[r] != 0; b1.aTop = aTopB[r]; b1.aBot = aBotB[r];
        b1.hasB = bHasB[r] != 0; b1.bTop = bTopB[r]; b1.bBot = bBotB[r];

        const float x0 = (float) (plot.getX() + px);
        const float x1 = x0 + 1.0f;

        if (! showWet)
        {
            // Dry only: the whole A band, one opaque colour.
            addRegion (pathA,
                       Region { b0.hasA, b0.aTop, b0.aBot },
                       Region { b1.hasA, b1.aTop, b1.aBot }, x0, x1);
            continue;
        }

        Regions r0, r1;
        splitBands (b0, r0);
        splitWetBands (b0, r0);
        splitBands (b1, r1);
        splitWetBands (b1, r1);
        for (int i = 0; i < 2; ++i)
        {
            addRegion (pathA, r0.aOnly[i], r1.aOnly[i], x0, x1);
            addRegion (pathB, r0.bOnly[i], r1.bOnly[i], x0, x1);
        }
        addRegion (pathMix, r0.mix, r1.mix, x0, x1);
    }

    // (40; adaptive span) Fill only in the full-buffer view: the
    // 2-px minimum band is already legible, and the old 2-px outline doubled every
    // trace to 4+ px. In Follow the window can make a sub-pixel diagonal ribbon,
    // so a THIN 1-px core keeps it visible without the old 4-px block.
    g.setColour (inputColour());
    g.fillPath (pathA);
    if (showWet)
    {
        g.setColour (wetColour());
        g.fillPath (pathB);
        g.setColour (overlapColour());
        g.fillPath (pathMix);
    }

    if (followPlayhead)
    {
        const juce::PathStrokeType core (1.0f, juce::PathStrokeType::mitered,
                                         juce::PathStrokeType::butt);
        g.setColour (inputColour());
        g.strokePath (pathA, core);
        if (showWet)
        {
            g.setColour (wetColour());
            g.strokePath (pathB, core);
            g.setColour (overlapColour());
            g.strokePath (pathMix, core);
        }
    }
}
