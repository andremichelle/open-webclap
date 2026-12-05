#pragma once

// Internal display primitives shared by the UiSpectrograph translation units
// (split: host/control, trail data, trail drawing). This header is not
// part of the public UI API and never touches an audio parameter.
//
// All values here are display-only: the log-frequency axis, the absolute
// display bandwidth, the colour-map floor and the trace geometry.

#include <juce_gui_basics/juce_gui_basics.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include "SpectralEngine.h"

namespace ui_spectro
{
    constexpr float kFloorDb = -90.0f;    // bottom of the colour map
    constexpr double kFMin = 5.0;         // frequency axis floor (was 20 Hz)
    constexpr double kFMaxDefault = 20000.0;
    constexpr double kBandwidthHz = 40.0; // absolute display bandwidth (item 4)
    constexpr float kHalfWidthMin = 1.2f; // rows; keeps a high line visible
    constexpr float kHalfWidthMax = 8.0f; // rows; cap at 8 rows half-width
    constexpr float kAxisStep = 0.25f;    // log -> linear blend step
    // Longest content history a drawn column may replay. The tap keeps ~1 s;
    // anything further back is a stall we resync past instead of redrawing.
    constexpr double kMaxContentLag = 0.5;
    // A tap time that has not advanced for this long means the measured content stream
    // stopped: a host clock frozen by a transport pause, or no processBlock. The column grid
    // then stops following the tap and keeps scrolling empty columns at the wall rate, so the
    // trace ends at the last measurement instead of freezing the last lines on the strip.
    // The first tap advance after that re-anchors the grid on the new time. A host block
    // longer than this (an unprocessed gap) is not realistic, so a big block is not a stall.
    constexpr double kTapStallSeconds = 0.5;

    // The one frequency-axis mapping shared by the content and the markers:
    // u = 0 is the log axis, u = 1 is the linear axis, in between a log/linear blend.
    // b = 0 is exactly the original log mapping.
    inline double axisNorm (double hz, double fMin, double fMax, float blend)
    {
        if (! (fMax > fMin))
            return 0.0;
        const double f = juce::jlimit (fMin, fMax, hz);
        const double logN = std::log (f / fMin) / std::log (fMax / fMin);
        const double linN = (f - fMin) / (fMax - fMin);
        return (1.0 - (double) juce::jlimit (0.0f, 1.0f, blend)) * logN
             + (double) juce::jlimit (0.0f, 1.0f, blend) * linN;
    }

    // Trace rendering: every partial is a float-coordinate,
    // antialiased juce::Path: a ~2 px full-level core plus a soft glow that
    // follows the absolute bandwidth. Connectors are real paths between the
    // same partial identity in adjacent columns; a birth/death simply has no
    // neighbour line, so nothing is ever drawn across the discontinuity.
    constexpr float kCoreWidthPx = 2.0f;     // core stroke width (2-3 px)
    constexpr double kMaxConnectOct = 4.0;   // kept as a safety bound (see drawColumn)
    // A connector joins the same partial identity across adjacent columns only
    // across a continuous LIVE glide. A live<->dying boundary is a break (the
    // dying rows keep their constant engine pitch; a partial whose last live
    // frequency differs from the frozen death pitch is still a jump, and the
    // interpolator reports both sides of that boundary as dying).
    //
    // The authoritative discontinuity test is the ENGINE TAP itself: when the same
    // identity's renderFreq jumps by more than kFrameJumpOct between two consecutive
    // hop frames inside the column interval, the trace breaks there (`jumpBefore`).
    // That is generic: a seed/refractor detune change, a death pitch freeze, a
    // tracker re-match or a ghost-plan step all show up as one frame-to-frame jump,
    // while a real glide (even a fast vibrato or a rapid low-partial sweep) moves a
    // small amount per frame and still connects. A row-span heuristic alone cannot
    // tell a fast glide from a jump.
    //
    // The row spans are the backstop for display-only columns (a synthetic or
    // clamped feed has no frame path): a small step connects; a larger step needs
    // real same-identity neighbours (a fabricated linear extrapolation used to make an
    // isolated two-column segment look like a continuous ramp, which is how a
    // birth/death jump got a connector) and a plausible step ratio. Two
    // columns that share one content time are one held sample spread over several
    // columns; a large step between them is a re-measurement jump, not a glide, so it
    // breaks. A held neighbour pair contributes no motion of its own, so it is not
    // counted as a flat tread.
    constexpr float kMaxConnectRows = 6.0f;
    constexpr float kStepRatio = 2.0f;      // a discontinuity is >2x its neighbours...
    constexpr float kStepMarginRows = 1.0f; // ...plus a stroke's worth of slack
    // At a trace edge (a birth or the live head) only one adjacent step exists to
    // compare against; a real sweep can accelerate into its first drawn column.
    constexpr float kEdgeStepRatio = 2.5f;
    // A frame-to-frame renderFreq step larger than this (octaves) is a discontinuity,
    // not motion. A real fast vibrato at the ~250 Hz hop rate changes well under this;
    // the smallest jump that can draw a visible vertical seam is above it.
    constexpr double kFrameJumpOct = 0.25;
    inline bool connectorSpansContinuousGlide (bool lineDying, bool neighbourDying,
                                               float rowSpan, float beforeSpan,
                                               float afterSpan, bool haveBefore,
                                               bool haveAfter, bool pairSameTime,
                                               bool beforeSameTime, bool afterSameTime,
                                               bool jumpBefore)
    {
        if (lineDying != neighbourDying)
            return false;   // live<->dying boundary
        if (jumpBefore)
            return false;   // the engine path is discontinuous across this pair
        if (rowSpan <= kMaxConnectRows)
            return true;    // an ordinary trace step (a glide, vibrato or hold tread)
        if (pairSameTime)
            return false;   // same content time, different value: a re-measurement jump
        if (! haveBefore && ! haveAfter)
            return false;   // an isolated segment is not evidence of a glide
        // A duplicate/held neighbour pair is the same content sample, so it is not a
        // flat plateau on either side of a step.
        const float before = haveBefore ? (beforeSameTime ? rowSpan : beforeSpan) : -1.0f;
        const float after  = haveAfter  ? (afterSameTime  ? rowSpan : afterSpan)  : -1.0f;
        if (haveBefore && haveAfter)
        {
            const float adjacent = 0.5f * (before + after);
            return rowSpan <= kStepRatio * adjacent + kStepMarginRows;
        }
        // A trace edge: judge the step against the one adjacent step that exists.
        const float edge = haveBefore ? before : after;
        return rowSpan <= kEdgeStepRatio * edge + kStepMarginRows;
    }

    // Display-only scroll modes: exactly 0.25x / 2x / 10x.
    constexpr double kSpeedFactors[3] = { 0.25, 2.0, 10.0 };

    juce::Colour trailBase();
    juce::Colour heatColour (float t);
    double topHz (const ss::SpectrumView& view);

    // The engine tap uses ss::partialKey; this alias keeps the call
    // sites readable and is the exact same packing.
    inline uint64_t identityKey (int channel, int slot, uint32_t birth)
    {
        return ss::partialKey (channel, slot, birth);
    }
}
