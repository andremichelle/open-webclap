#pragma once

// UiHistory — the UI-only waveform history.
//
// The engine keeps the input history (30 s look-back horizon) and exposes it
// through a read-only copy, but copying the full 30 s every UI frame is far
// too heavy. The waveform therefore uses two cheap representations:
//
//   * a DECIMATED min/max envelope over the whole 30 s horizon, in a small
//     ring of ~4096 buckets (a few thousand columns), and
//   * a HIGH-RESOLUTION recent ring of 4096 samples per signal, used by the
//     live Follow window's wet trace (B, tagged at the playhead).
//
// A third, tiny source feeds the Follow window's input (A):
// a read-only copy of the engine's REAL 30 s history around the analysis
// playhead (`SpectralEngine::copyHistoryAt`), because the hi-res ring only
// holds the newest samples, so A would be absent whenever the playhead is far
// behind them. The processor takes that copy live at 60 Hz (one lock with
// readPos, span + 25 %) so A is present every frame; the 20 Hz snapshot copy remains a
// headless-paint fallback. The wet (B) is generated at the playhead, so its
// tags are always around it and B keeps using the hi-res ring.
//
// The input (A) comes from the decimated ring, the high-resolution ring or the
// playhead copy above; the wet output (B) is not in the engine at all, so
// `SpectralStretchAudioProcessor` feeds both signals here from `processBlock`
// (the input before rendering, the wet output afterwards).
// This is UI-only bookkeeping: it never changes the audio output and it does
// not touch the engine sources.
//
// Threading: the audio thread is the only writer, the message thread the only
// reader. Every published value is a plain `std::atomic` (relaxed/acquire-
// release), so the audio thread never takes a lock and never waits for the UI.
// A torn cross-value view is harmless for a display (the next frame corrects
// it); individual values are always well-defined.

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace ss
{
// Samples copied from the engine's real input history around the
// analysis playhead for the Follow window. 2048 covers the old fixed 10 ms
// window (480 samples at 48 kHz, 1920 at 192 kHz) several times over; 
// keeps the snapshot copy as a fallback and takes a live window-sized copy at
// 60 Hz through getFollowWindow().
constexpr int kWaveformFollowCopySamples = 2048;

// The Follow window is at least 10 ms and at least two display
// frames of the playhead's live motion. At 1x that is 33 ms (1600 samples at
// 48 kHz) so consecutive frames overlap instead of jumping by more than their
// own width. The window is capped at 150 ms (the copy margin below keeps the
// drawn span fully inside the live mono copy).
constexpr double kWaveformFollowMinSeconds  = 0.010;
constexpr double kWaveformFollowMaxSeconds  = 0.150;
constexpr double kWaveformFollowCopyMargin  = 0.25;

// Live Follow span from the engine's actual per-sample playhead step. effSpeed
// is the readPos advance per sample (the engine clamps forward speeds > 1 to
// the newest recorded input, so the live value is the honest motion).
inline int waveformFollowWindowSamples (double sampleRate, double effSpeed) noexcept
{
    if (sampleRate <= 0.0)
        return 480;
    const double motion = 2.0 * std::abs (effSpeed) * sampleRate / 60.0;
    const double lo = kWaveformFollowMinSeconds * sampleRate;
    const double hi = kWaveformFollowMaxSeconds * sampleRate;
    return std::max (2, (int) std::llround (std::min (hi, std::max (lo, motion))));
}

// The copy covers the drawn span plus 25 %, so the window never leaves it.
inline int waveformFollowCopySamples (int windowSamples) noexcept
{
    return std::max (2, (int) std::llround ((double) windowSamples
                                            * (1.0 + kWaveformFollowCopyMargin)));
}

// Cheap 60 Hz playhead metadata for the waveform. No arrays are copied:
// the editor's 60 Hz tick uses this so the follow window and the full-buffer scroll
// move every frame, while the expensive WaveSnapshot copy stays at 20 Hz.
struct PlaybackInfo
{
    double readPos = 0.0;
    int64_t writeCount = 0;
    double effSpeed = 1.0;
};

// One-lock live Follow read: the playhead metadata plus the span
// the UI should draw and the absolute history start of the caller's mono copy.
// adds the same live read for the WET ring (a lock-free atomic copy at
// 60 Hz), so B no longer depends on the 20 Hz snapshot.
struct FollowWindowInfo
{
    double readPos = 0.0;
    int64_t writeCount = 0;
    double effSpeed = 1.0;
    int samples = 480;     // live drawn span, from waveformFollowWindowSamples()
    int64_t start = 0;     // absolute input sample of monoOut[0]
};

struct WaveSnapshot
{
    double sampleRate = 0.0;
    double lagMax = 0.0;
    double readPos = 0.0;
    double effSpeed = 1.0;
    int64_t writeCount = 0;
    int latency = 0;
    int bucketSize = 1;
    int bucketCount = 0;
    int hiRes = 0;
    int64_t hiInputLatest = 0;
    int64_t hiWetLatest = 0;

    // Decimated whole-buffer envelope (one entry per bucket).
    std::vector<float> inMin, inMax, wetMin, wetMax;
    std::vector<int64_t> inStart, wetStart;

    // Recent high-resolution rings (index = absolute sample & (hiRes - 1)).
    std::vector<float> hiIn, hiWet;
    std::vector<int64_t> hiInTag, hiWetTag;

    // Engine history AROUND the analysis playhead, mono mix: the
    // followMono[i] sample sits at absolute input position followStart + i.
    // The hi-res rings only hold the NEWEST ~4096 samples, so at a mid-history
    // playhead (slow speed, locate, a full 30 s buffer) they have no A at all;
    // this copy is what the Follow window draws A from. Filled by the processor
    // with SpectralEngine::copyHistoryAt (pure read) at 20 Hz.
    int64_t followStart = 0;
    std::vector<float> followMono;

    // UI-only warm signal. `resetEpoch` advances on a prepare (the history is
    // cleared) and on a history-preserving FFT/hop re-prepare. A cleared
    // history is already detected by used < capacity; `warmUntilWrite` adds a
    // short input-time hold after a history-preserving reset so the waveform
    // can show a brief WARMING UP toast even though the trace is kept. Both
    // are display metadata only and never reach the audio path.
    uint64_t resetEpoch = 0;
    int64_t warmUntilWrite = 0;
};

class UiWaveHistory
{
public:
    static constexpr int kBuckets = 4096;
    static constexpr int kHiRes = 4096;   // power of two

    UiWaveHistory() { reset(); }

    // Message thread / prepare. Safe to call repeatedly; drops the old view.
    void prepare (double newSampleRate, double lagMaxSeconds)
    {
        const double newLag = std::max (0.0, lagMaxSeconds) * std::max (1.0, newSampleRate);
        fs.store (newSampleRate, std::memory_order_relaxed);
        lag.store (newLag, std::memory_order_relaxed);
        const int newBucket = (int) std::max<long long> (1, (long long) std::ceil (newLag / (double) kBuckets));
        bucketSize.store (newBucket, std::memory_order_relaxed);
        reset();
    }

    // Audio thread: one input sample (mono mix). Uses/publishes its own
    // monotonically increasing absolute position.
    void pushInput (float mono) noexcept
    {
        const int64_t pos = inputCount++;
        addDecimated (mono, pos, inMin, inMax, inStart);
        pushHiRes (mono, pos, hiIn, hiInTag, hiInputLatest);
    }

    // Audio thread: one wet output sample at an absolute INPUT position
    // (the engine playhead position it reconstructs), so B overlays A in the
    // same input-time axis.
    void pushWet (float mono, int64_t pos) noexcept
    {
        if (pos < 0)
            return;
        addDecimated (mono, pos, wetMin, wetMax, wetStart);
        pushHiRes (mono, pos, hiWet, hiWetTag, hiWetLatest);
    }

    void getSnapshot (WaveSnapshot& out) const
    {
        out.sampleRate = fs.load (std::memory_order_relaxed);
        out.lagMax = lag.load (std::memory_order_relaxed);
        out.bucketSize = bucketSize.load (std::memory_order_relaxed);
        out.bucketCount = kBuckets;
        out.hiRes = kHiRes;
        out.hiInputLatest = hiInputLatest.load (std::memory_order_acquire);
        out.hiWetLatest = hiWetLatest.load (std::memory_order_acquire);

        out.inMin.resize (kBuckets);
        out.inMax.resize (kBuckets);
        out.wetMin.resize (kBuckets);
        out.wetMax.resize (kBuckets);
        out.inStart.resize (kBuckets);
        out.wetStart.resize (kBuckets);
        for (int i = 0; i < kBuckets; ++i)
        {
            out.inStart[(size_t) i] = inStart[i].load (std::memory_order_acquire);
            out.wetStart[(size_t) i] = wetStart[i].load (std::memory_order_acquire);
            out.inMin[(size_t) i] = inMin[i].load (std::memory_order_relaxed);
            out.inMax[(size_t) i] = inMax[i].load (std::memory_order_relaxed);
            out.wetMin[(size_t) i] = wetMin[i].load (std::memory_order_relaxed);
            out.wetMax[(size_t) i] = wetMax[i].load (std::memory_order_relaxed);
        }

        out.hiIn.resize (kHiRes);
        out.hiWet.resize (kHiRes);
        out.hiInTag.resize (kHiRes);
        out.hiWetTag.resize (kHiRes);
        for (int i = 0; i < kHiRes; ++i)
        {
            out.hiInTag[(size_t) i] = hiInTag[i].load (std::memory_order_acquire);
            out.hiWetTag[(size_t) i] = hiWetTag[i].load (std::memory_order_acquire);
            out.hiIn[(size_t) i] = hiIn[i].load (std::memory_order_relaxed);
            out.hiWet[(size_t) i] = hiWet[i].load (std::memory_order_relaxed);
        }
    }

    // Copies the wet ring over an absolute input range. The wet output is
    // only generated up to the playhead, so positions not yet rendered are left as
    // quiet_NaN (the display treats them as absent, never as silence). Every value is
    // a plain atomic read: the audio thread never waits, and a torn sample only shows
    // for one 60 Hz frame (the next read corrects it).
    void copyWetRange (int64_t start, int length, std::vector<float>& out) const
    {
        const int n = std::max (0, length);
        out.assign ((size_t) n, std::numeric_limits<float>::quiet_NaN());
        for (int i = 0; i < n; ++i)
        {
            const int64_t pos = start + (int64_t) i;
            if (pos < 0)
                continue;
            const int idx = (int) (pos & (int64_t) (kHiRes - 1));
            if (hiWetTag[(size_t) idx].load (std::memory_order_acquire) == pos)
                out[(size_t) i] = hiWet[(size_t) idx].load (std::memory_order_relaxed);
        }
    }

private:
    static constexpr int64_t kTagEmpty = std::numeric_limits<int64_t>::min();

    void reset()
    {
        inputCount = 0;
        for (int i = 0; i < kBuckets; ++i)
        {
            inStart[i].store (kTagEmpty, std::memory_order_relaxed);
            wetStart[i].store (kTagEmpty, std::memory_order_relaxed);
            inMin[i].store (0.0f, std::memory_order_relaxed);
            inMax[i].store (0.0f, std::memory_order_relaxed);
            wetMin[i].store (0.0f, std::memory_order_relaxed);
            wetMax[i].store (0.0f, std::memory_order_relaxed);
        }
        for (int i = 0; i < kHiRes; ++i)
        {
            hiInTag[i].store (kTagEmpty, std::memory_order_relaxed);
            hiWetTag[i].store (kTagEmpty, std::memory_order_relaxed);
            hiIn[i].store (0.0f, std::memory_order_relaxed);
            hiWet[i].store (0.0f, std::memory_order_relaxed);
        }
        hiInputLatest.store (0, std::memory_order_relaxed);
        hiWetLatest.store (0, std::memory_order_relaxed);
    }

    void addDecimated (float v, int64_t pos,
                       std::atomic<float>* mins, std::atomic<float>* maxs,
                       std::atomic<int64_t>* starts) noexcept
    {
        if (pos < 0)
            return;
        const int64_t b = pos / (int64_t) std::max (1, bucketSize.load (std::memory_order_relaxed));
        const int idx = (int) (b % (int64_t) kBuckets);

        if (starts[idx].load (std::memory_order_relaxed) != b)
        {
            mins[idx].store (v, std::memory_order_relaxed);
            maxs[idx].store (v, std::memory_order_relaxed);
            starts[idx].store (b, std::memory_order_release);   // publish last
        }
        else
        {
            mins[idx].store (std::min (mins[idx].load (std::memory_order_relaxed), v),
                             std::memory_order_relaxed);
            maxs[idx].store (std::max (maxs[idx].load (std::memory_order_relaxed), v),
                             std::memory_order_relaxed);
        }
    }

    static void pushHiRes (float v, int64_t pos,
                           std::atomic<float>* data,
                           std::atomic<int64_t>* tags,
                           std::atomic<int64_t>& latest) noexcept
    {
        if (pos < 0)
            return;
        const int idx = (int) (pos & (int64_t) (kHiRes - 1));
        data[idx].store (v, std::memory_order_relaxed);
        tags[idx].store (pos, std::memory_order_release);   // publish last
        latest.store (pos, std::memory_order_release);
    }

    std::atomic<double> fs { 48000.0 };
    std::atomic<double> lag { 0.0 };
    std::atomic<int> bucketSize { 1 };

    std::atomic<float> inMin[kBuckets], inMax[kBuckets];
    std::atomic<float> wetMin[kBuckets], wetMax[kBuckets];
    std::atomic<int64_t> inStart[kBuckets], wetStart[kBuckets];

    std::atomic<float> hiIn[kHiRes], hiWet[kHiRes];
    std::atomic<int64_t> hiInTag[kHiRes], hiWetTag[kHiRes];
    std::atomic<int64_t> hiInputLatest { 0 }, hiWetLatest { 0 };

    // Audio thread only.
    int64_t inputCount = 0;
};
} // namespace ss
