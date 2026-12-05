#include "UiSpectrograph.h"
#include "UiSpectroTrace.h"

#include <algorithm>
#include <array>
#include <cmath>

// Trace DRAWING half of UiSpectrograph: one stored column -> the
// antialiased float-coordinate core/glow paths plus the identity-based
// connector half-segments, and the run-of-columns redraw used by the live tail
// and by a full re-render. Moved verbatim out of UiSpectrograph.cpp; the trail
// data lives in UiSpectroTrail.cpp and the host/control half in UiSpectrograph.cpp.
//
// A column is rasterised in COLOUR BUCKETS: every line and connector
// first appends its sub-path to a small per-level-bucket Path, then each bucket
// is stroked once per glow layer / core / connector side. One column therefore
// costs a bounded number of `strokePath` calls instead of six per partial (the
// message-thread stall on AXIS/TILT re-renders). The live tail and a later full
// re-render call this same routine, so they stay pixel-identical.

using namespace ui_spectro;

namespace
{
    // The level map is continuous, but a 1-px column only needs a
    // bounded ramp. The opaque core keeps 16 steps so a 6 dB/oct tilt visibly
    // recolours and the level-map gates stay exact at the
    // endpoints (t = 0 black, t = 1 white); the low-alpha glow and the 0.45
    // connector use fewer buckets, where the half-bin error is invisible.
    constexpr int kCoreBins = 16;
    constexpr int kGlowBins = 6;
    constexpr int kConnectorBins = 8;
}

void UiSpectrograph::drawColumn (juce::Graphics& g, int x, int width, int height,
                                 const DisplayColumn& column,
                                 const DisplayColumn* previous,
                                 const DisplayColumn* next,
                                 const DisplayColumn* previous2,
                                 const DisplayColumn* next2)
{
    if (width <= 0 || height <= 0)
        return;

    // Each column is drawn deterministically from its own and its neighbours'
    // stored data, in a 1-column LOCAL scratch image, so re-drawing it later is
    // exact: the rasteriser always sees the same small coordinates, never an
    // x-dependent float offset (which left a handful of 1-LSB differences
    // between the live tail and a full re-render). The finished column is then
    // blitted opaquely into its slot.
    static thread_local juce::Image columnImage;
    if (! columnImage.isValid() || columnImage.getWidth() != width
        || columnImage.getHeight() != height)
        columnImage = juce::Image (juce::Image::ARGB, width, height, true);

    const double fMax = topHz (lastView);
    if (! (fMax > kFMin))
    {
        {
            juce::Graphics cg (columnImage);
            cg.fillAll (trailBase());
        }
        g.drawImage (columnImage, x, 0, width, height, 0, 0, width, height);   // blit the cleared column
        return;
    }

    {
            juce::Graphics cg (columnImage);
            cg.fillAll (trailBase());

            const float lastRowPx = (float) (height - 1);

            // The same axisNorm mapping the markers and rowForHzFloat use:
            // 0 = log, 1 = linear, blended in between. Path coordinates are never rounded.
            auto rowOf = [&] (double hz)
            {
                const double tF = axisNorm (hz, kFMin, fMax, axisBlend);
                return (1.0f - (float) juce::jlimit (0.0, 1.0, tF)) * lastRowPx;
            };
            // Fixed full-scale reference; the display tilt is a gain in dB/oct around
            // 1 kHz, applied to the TRUE frequency.
            auto levelOf = [&] (double hz, float amp)
            {
                const double f = juce::jlimit (kFMin, fMax, hz);
                const double db = 20.0 * std::log10 ((double) juce::jmax (1.0e-7f, amp))
                                + (double) displayTilt * std::log2 (f / 1000.0);
                return juce::jlimit (0.0f, 1.0f, (float) ((db - kFloorDb) / (0.0 - kFloorDb)));
            };

            // Same-identity lookup in a neighbour column. A missing line is
            // a birth/death boundary: no connector is drawn across it.
            auto findLine = [&] (const DisplayColumn* col, uint64_t key) -> const DisplayLine*
            {
                if (col == nullptr)
                    return nullptr;
                auto it = std::lower_bound (col->byId.begin(), col->byId.end(), key,
                                            [] (const IdEntry& e, uint64_t k) { return e.key < k; });
                if (it == col->byId.end() || it->key != key)
                    return nullptr;
                return &col->lines[(size_t) it->index];
            };
            auto octaveGap = [] (float a, float b)
            {
                return std::abs (std::log2 (juce::jmax (1.0e-3f, a) / juce::jmax (1.0e-3f, b)));
            };
            // Two stored columns that share one content time are the same sample held
            // across several display columns (a clamped or synthetic feed), not a step.
            auto sameTime = [] (const DisplayColumn* a, const DisplayColumn* b)
            {
                return a != nullptr && b != nullptr
                    && std::abs (a->time - b->time) <= 1.0e-9;
            };

            const float cx = 0.5f;   // pixel-column centre in LOCAL column coordinates

            struct Layer { float len; float alpha; };
            constexpr Layer kGlowLayers[] = { { 1.00f, 0.08f }, { 0.55f, 0.10f }, { 0.28f, 0.10f } };
            constexpr int kGlowLayerCount = (int) (sizeof (kGlowLayers) / sizeof (kGlowLayers[0]));
            constexpr float kConnectorAlpha = 0.45f;   // dimmer than the point core, so
                                                       // the current partial stays brightest
            // The 0.45-alpha connector next to a 0 dB white core was
            // ~46 % brightness, so a steep vibrato read as bright dots on a line that
            // vanished in a downscaled screenshot (the user's "white dots along the
            // sine"). The connector now follows the level: 0.45 at low levels, 0.65 at
            // full level, so a 0 dB trace is a continuous, clearly visible line while the
            // 2-px core stays the brightest part.
            auto connectorAlpha = [kConnectorAlpha] (float levelT)
            {
                return kConnectorAlpha + 0.20f * juce::jlimit (0.0f, 1.0f, levelT);
            };

            // Sub-path collectors, batched per colour bucket so a column costs a
            // bounded number of strokePath calls instead of six per partial. The CORE keeps
            // the finest ramp (it is the opaque point, so the per-level colour and tilt
            // recolour gates need it); the low-alpha glow and the dim connectors use fewer
            // buckets, where the quantisation is not visible at 1-column width.
            struct GlowPaths { juce::Path layer[kGlowLayerCount]; };
            struct ColumnScratch
            {
                std::array<GlowPaths, kGlowBins> glow;
                std::array<juce::Path, kCoreBins> core;
                std::array<juce::Path, kConnectorBins> previousConn, nextConn;
            };
            // Reuse the collector Paths across columns: a full history is hundreds to
            // thousands of columns and constructing/freeing them per column showed up in
            // the profile. drawColumn runs on the message thread.
            static thread_local ColumnScratch scratch;
            for (auto& bucket : scratch.glow)
                for (auto& glow : bucket.layer) glow.clear();
            for (auto& p : scratch.core) p.clear();
            for (auto& p : scratch.previousConn) p.clear();
            for (auto& p : scratch.nextConn) p.clear();

            std::array<float, kGlowBins> glowT {};
            std::array<float, kCoreBins> coreT {};
            std::array<float, kConnectorBins> connT {};
            std::array<bool, kGlowBins> glowUsed {};
            std::array<bool, kCoreBins> coreUsed {};
            std::array<bool, kConnectorBins> connUsed {};

            auto binOf = [] (float t, int bins)
            {
                return juce::jlimit (0, bins - 1,
                                     (int) std::lround (juce::jlimit (0.0f, 1.0f, t)
                                                        * (float) (bins - 1)));
            };
            auto binFor = [&] (float t, int bins, float* binT, bool* used)
            {
                const int b = binOf (t, bins);
                binT[b] = (float) b / (float) (bins - 1);
                used[b] = true;
                return b;
            };
            auto addVertical = [] (juce::Path& p, float xPos, float y0, float y1)
            {
                p.startNewSubPath (xPos, y0);
                p.lineTo (xPos, y1);
            };
            auto appendCubic = [] (juce::Path& p, float x0, float y0, float x1, float y1,
                                   float x2, float y2, float x3, float y3)
            {
                p.startNewSubPath (x1, y1);
                p.cubicTo (x1 + (x2 - x0) / 6.0f, y1 + (y2 - y0) / 6.0f,
                           x2 - (x3 - x1) / 6.0f, y2 - (y3 - y1) / 6.0f,
                           x2, y2);
            };

            for (const auto& line : column.lines)
            {
                const float y = rowOf ((double) line.hz);
                const float t = levelOf ((double) line.hz, line.amp);
                const float half = bandHalfWidthRows ((double) line.hz, height);
                const uint64_t key = line.key;

                const int gb = binFor (t, kGlowBins, glowT.data(), glowUsed.data());
                if (! connectorsOnlyForTest)
                {
                    for (int l = 0; l < kGlowLayerCount; ++l)
                    {
                        const float h = juce::jmax (0.35f, half * kGlowLayers[l].len);
                        addVertical (scratch.glow[(size_t) gb].layer[l], cx, y - h, y + h);
                    }

                    // A short fractional vertical core makes the point itself antialiased
                    // even when no neighbour exists (the first/last column of a trace).
                    const int cb = binFor (t, kCoreBins, coreT.data(), coreUsed.data());
                    addVertical (scratch.core[(size_t) cb], cx, y - 0.5f, y + 0.5f);
                }

                // Connect only to the SAME partial identity, and only across a
                // continuous glide. The engine tap decides: a renderFreq jump between
                // consecutive hop frames (breakBefore) or a live<->dying boundary ends
                // the connector, so a seed/refractor change, a death pitch freeze, a
                // tracker re-match or a hold tick reads as a break instead of a vertical
                // bar. The row spans are the backstop for columns with no frame path.
                if (traceInterp == 2)
                    continue;

                if (const DisplayLine* pl = findLine (previous, key))
                {
                    if (line.breakBefore)
                        ++jumpBreaksSkipped;
                    const DisplayLine* pl2 = findLine (previous2, key);
                    const DisplayLine* nl  = findLine (next, key);
                    const float yPrev = rowOf ((double) pl->hz);
                    const bool haveBefore = pl2 != nullptr;
                    const bool haveAfter  = nl != nullptr;
                    const float yPrev2 = haveBefore ? rowOf ((double) pl2->hz) : yPrev;
                    const float yNext  = haveAfter  ? rowOf ((double) nl->hz)  : y;
                    if (octaveGap (line.hz, pl->hz) <= kMaxConnectOct
                        && connectorSpansContinuousGlide (line.dying, pl->dying,
                                                          std::abs (y - yPrev),
                                                          std::abs (yPrev - yPrev2),
                                                          std::abs (yNext - y),
                                                          haveBefore, haveAfter,
                                                          sameTime (previous, &column),
                                                          sameTime (previous2, previous),
                                                          sameTime (next, &column),
                                                          line.breakBefore))
                    {
                        const int nb = binFor (juce::jmax (t, levelOf ((double) pl->hz, pl->amp)),
                                               kConnectorBins, connT.data(), connUsed.data());
                        auto& conn = scratch.previousConn[(size_t) nb];
                        if (traceInterp == 1)
                        {
                            // Do not let the cubic's far control point reach across a
                            // broken neighbour: a jump one column away would bow this
                            // otherwise flat segment into a vertical seam.
                            const float cp0 = std::abs (yPrev - yPrev2) <= kMaxConnectRows
                                                ? yPrev2 : yPrev;
                            const float cp3 = std::abs (yNext - y) <= kMaxConnectRows
                                                ? yNext : y;
                            appendCubic (conn, -1.5f, cp0, -0.5f, yPrev,
                                         0.5f, y, 1.5f, cp3);
                        }
                        else
                        {
                            conn.startNewSubPath (-0.5f, yPrev);
                            conn.lineTo (0.5f, y);
                        }
                    }
                }

                if (const DisplayLine* nl = findLine (next, key))
                {
                    if (nl->breakBefore)
                        ++jumpBreaksSkipped;
                    const DisplayLine* pl  = findLine (previous, key);
                    const DisplayLine* nl2 = findLine (next2, key);
                    const float yNext = rowOf ((double) nl->hz);
                    const bool haveBefore = pl != nullptr;
                    const bool haveAfter  = nl2 != nullptr;
                    const float yPrev  = haveBefore ? rowOf ((double) pl->hz)  : y;
                    const float yNext2 = haveAfter  ? rowOf ((double) nl2->hz) : yNext;
                    if (octaveGap (line.hz, nl->hz) <= kMaxConnectOct
                        && connectorSpansContinuousGlide (line.dying, nl->dying,
                                                          std::abs (yNext - y),
                                                          std::abs (y - yPrev),
                                                          std::abs (yNext2 - yNext),
                                                          haveBefore, haveAfter,
                                                          sameTime (&column, next),
                                                          sameTime (previous, &column),
                                                          sameTime (next, next2),
                                                          nl->breakBefore))
                    {
                        const int nb = binFor (juce::jmax (t, levelOf ((double) nl->hz, nl->amp)),
                                               kConnectorBins, connT.data(), connUsed.data());
                        auto& conn = scratch.nextConn[(size_t) nb];
                        if (traceInterp == 1)
                        {
                            const float cp0 = std::abs (y - yPrev) <= kMaxConnectRows
                                                ? yPrev : y;
                            const float cp3 = std::abs (yNext2 - yNext) <= kMaxConnectRows
                                                ? yNext2 : yNext;
                            appendCubic (conn, -0.5f, cp0, 0.5f, y,
                                         1.5f, yNext, 2.5f, cp3);
                        }
                        else
                        {
                            conn.startNewSubPath (0.5f, y);
                            conn.lineTo (1.5f, yNext);
                        }
                    }
                }
            }

            const juce::PathStrokeType stroke (kCoreWidthPx,
                                               juce::PathStrokeType::mitered,
                                               juce::PathStrokeType::butt);
            for (int b = 0; b < kGlowBins; ++b)
            {
                if (! glowUsed[(size_t) b])
                    continue;
                const juce::Colour colour = heatColour (glowT[(size_t) b]);
                for (int l = 0; l < kGlowLayerCount; ++l)
                {
                    auto& p = scratch.glow[(size_t) b].layer[l];
                    if (p.isEmpty())
                        continue;
                    cg.setColour (colour.withAlpha (kGlowLayers[l].alpha));
                    cg.strokePath (p, stroke);
                }
            }
            for (int b = 0; b < kCoreBins; ++b)
            {
                if (! coreUsed[(size_t) b])
                    continue;
                auto& p = scratch.core[(size_t) b];
                if (p.isEmpty())
                    continue;
                cg.setColour (heatColour (coreT[(size_t) b]).withAlpha (1.0f));
                cg.strokePath (p, stroke);
            }
            for (int b = 0; b < kConnectorBins; ++b)
            {
                if (! connUsed[(size_t) b])
                    continue;
                const juce::Colour colour = heatColour (connT[(size_t) b]);
                auto& prevPath = scratch.previousConn[(size_t) b];
                auto& nextPath = scratch.nextConn[(size_t) b];
                if (! prevPath.isEmpty())
                {
                    cg.setColour (colour.withAlpha (connectorAlpha (connT[(size_t) b])));
                    cg.strokePath (prevPath, stroke);
                }
                if (! nextPath.isEmpty())
                {
                    cg.setColour (colour.withAlpha (connectorAlpha (connT[(size_t) b])));
                    cg.strokePath (nextPath, stroke);
                }
            }
    } // local column image

    g.drawImage (columnImage, x, 0, width, height, 0, 0, width, height);
}

void UiSpectrograph::drawHistoryRange (juce::Graphics& g, int fromX, int count, int height)
{
    // Every stored column is drawn with its actual neighbours, so the live
    // tail and any later full re-render produce identical pixels.
    const int n = (int) history.size();
    for (int i = 0; i < count; ++i)
    {
        const int x = fromX + i;
        if (x < 0 || x >= n)
            continue;
        const DisplayColumn* prev  = x > 0     ? &history[(size_t) x - 1] : nullptr;
        const DisplayColumn* next  = x + 1 < n ? &history[(size_t) x + 1] : nullptr;
        const DisplayColumn* prev2 = x > 1     ? &history[(size_t) x - 2] : nullptr;
        const DisplayColumn* next2 = x + 2 < n ? &history[(size_t) x + 2] : nullptr;
        drawColumn (g, x, 1, height, history[(size_t) x], prev, next, prev2, next2);
    }
}
