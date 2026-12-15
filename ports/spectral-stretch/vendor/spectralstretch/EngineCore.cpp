// EngineCore.cpp
// ----------------------------------------------------------------------------
// SpectralStretch engine: setup, reset, per-sample render, playhead, frame loading.
// (Split out of the former single-header engine; behaviour unchanged.)
// ----------------------------------------------------------------------------

#include "SpectralEngine.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

namespace ss
{
    // Globally monotonic so a mid-playback FFT/prepare change (which builds a
    // scratch engine and swaps it in) always looks like a new epoch to the UI, even though
    // the new engine object's local counter starts fresh.
    static std::atomic<uint64_t> gPartialEpoch { 0 };

    static uint64_t nextPartialEpoch() noexcept
    {
        return gPartialEpoch.fetch_add (1, std::memory_order_relaxed) + 1;
    }

// ------------------------------------------------------------------ setup
// Allocates every N-dependent structure (long window + FFT, peak buffers, short/noise
// analysis, and the per-channel bank/tracking/noise + a fresh input-history buffer) for
// the current fs / nCh. It intentionally leaves writeCount, the playhead, the detune table
// and the seed untouched, so it can be re-run to change the FFT size mid-playback.
void SpectralEngine::allocate (int fftSize)
{
    // fftSize is snapped to a power of two in [256, 32768]. 32768 is the reference
    // SpectralSuite's maximum stable size (its interactor reduces the overlap to 2 and marks
    // anything above as unstable); Auto still caps at 8192 to keep the window ~42.6 ms.
    int order = 8;
    while (order < 15 && (1 << order) < fftSize) ++order;
    N = 1 << order;
    M = N / 2;

    // The divisor is a member set by prepare; the default 32 is the original
    // constant, so the default hop (and latency) is bit-identical.
    hop = std::max (16, N / std::max (1, hopDivisor));
    latency = M + hop;
    fft.init (order);

    binHz = static_cast<float> (fs / N);
    lagMax = std::ceil (maxZoneSeconds * fs);

    // Hop-rate partial tap: a compact heap ring of live partials at ~250 Hz.
    // It only exposes state the analysis already computed; no DSP path reads it.
    allocatePartialFrameStorage();
    publishScratch.resize (static_cast<size_t> (kMaxPartials));
    partialFrameWrite = 0;
    partialSeekFrame = 0;
    partialFrameHop = 0;
    {
        const double hopRate = hop > 0 ? fs / static_cast<double> (hop) : 250.0;
        partialFrameStride = std::max (1, static_cast<int> (std::lround (hopRate / 250.0)));
    }
    partialEpoch = nextPartialEpoch();
    partialEpochIsSeek = false;

    bufSize = nextPow2 (static_cast<int64_t> (lagMax) + 2 * N + 8192);
    mask = static_cast<int64_t> (bufSize) - 1;

    // long window (periodic Hann => exactly symmetric around index N/2)
    window.resize (static_cast<size_t> (N));
    for (int i = 0; i < N; ++i)
        window[static_cast<size_t> (i)] = 0.5f * (1.0f - std::cos (kTwoPi * static_cast<float> (i) / static_cast<float> (N)));

    frame.assign (static_cast<size_t> (N), 0.0f);
    tmp.assign (static_cast<size_t> (N + 8), 0.0f);
    re.assign (static_cast<size_t> (M + 2), 0.0f);
    im.assign (static_cast<size_t> (M + 2), 0.0f);
    m2.assign (static_cast<size_t> (M + 2), 0.0f);
    tonal.assign (static_cast<size_t> (M + 2), 0);

    kLo = std::max (1, static_cast<int> (std::ceil (5.0f / binHz)));
    kHi = std::min (M - 2, static_cast<int> (std::floor (0.49 * fs / static_cast<double> (binHz))));
    kFrameLo = std::max (1, static_cast<int> (std::ceil (20.0f / binHz)));   // legacy reference

    const float gateAmp = 3.0e-5f; // ~ -90 dBFS sinusoid
    const float gateMag = gateAmp * static_cast<float> (N) * 0.25f;
    gateM2 = gateMag * gateMag;

    // gentle selection weighting (only decides WHICH peaks are kept, not their level)
    selTilt.assign (static_cast<size_t> (M + 2), 1.0f);
    for (int k = 0; k <= M; ++k)
    {
        const float f = std::max (1.0f, static_cast<float> (k) * binHz);
        selTilt[static_cast<size_t> (k)] = std::clamp (std::pow (f / 1000.0f, 0.30f), 0.5f, 3.0f);
    }

    // Octave band map for the bank-cap distribution: band b covers the contiguous
    // bins [lo, 2*lo-1] (one octave), from the scan's low cut up to kHi.
    quotaBandOf.assign (static_cast<size_t> (M + 2), 0);
    {
        int b = 0, lo = kLo;
        while (lo <= kHi && b < kQuotaBands)
        {
            const int hi = std::min (kHi, lo * 2 - 1);
            for (int k = lo; k <= hi; ++k) quotaBandOf[static_cast<size_t> (k)] = static_cast<uint8_t> (b);
            ++b;
            lo = hi + 1;
        }
        nQuotaBands = b;
    }

    const size_t maxPk = static_cast<size_t> (M);
    candBin.assign (maxPk, 0);
    candMag.assign (maxPk, 0.0f);
    pkBin.assign (maxPk, 0);
    pkMag.assign (maxPk, 0.0f);
    pkScore.assign (maxPk, 0.0f);
    scoreTmp.assign (maxPk, 0.0f);
    pkFreq.assign (maxPk, 0.0f);
    pkAmp.assign (maxPk, 0.0f);
    pkAmpRaw.assign (maxPk, 0.0f);
    pkCr.assign (maxPk, 0.0f);
    pkCi.assign (maxPk, 0.0f);
    pkSlot.assign (maxPk, -1);
    pkBorn.assign (maxPk, 0);
    pkBand.assign (maxPk, -1);
    pkGhost.assign (maxPk, 0);        // 0 = measured partial, 1 = clone
    pkGhostKey.assign (maxPk, -1);    // blur ghost plan identity (-1 = none)
    pkGhostQr.assign (maxPk, 1.0f);   // blur ghost stereo image q (R = L * q)
    pkGhostQi.assign (maxPk, 0.0f);
    pkGhostQOk.assign (maxPk, 0);
    pkLow.assign (maxPk, 0);          // 1 = sub-cut low-band line
    pkGridSemis.assign (maxPk, 0.0f); // signed pitch-grid snap offset (semitones)
    // bank-cap distribution scratch: one keep flag per detected peak, one quota
    // per octave band, one dropped-power / kept-power accumulator per band.
    pkKeep.assign (maxPk, 0);
    quotaQuota.assign (static_cast<size_t> (kQuotaBands), 0);
    foldDrop.assign (static_cast<size_t> (kQuotaBands), 0.0f);
    foldKeep.assign (static_cast<size_t> (kQuotaBands), 0.0f);
    foldActive = false;
    cloneSrc.assign (maxPk, 0);       // slot-budget candidate scratch
    mergePeaks.assign (maxPk, MergePeak {});   // ascending merge buffer
    // blur plan: one source entry / count per measured peak, one ghost entry and
    // one emitted MergePeak per ghost (never more than the bank), plus a stable order scratch.
    blurSrc.assign (kMaxPartials, BlurSrc {});
    blurGhost.assign (kMaxPartials, BlurGhost {});
    blurCloud.assign (kMaxPartials, MergePeak {});
    blurCount.assign (kMaxPartials, 0);
    blurOrder.assign (kMaxPartials, 0);
    blurKeySlot.assign (kMaxPartials, -1);
    nBlurSrc = 0;
    nBlurGhost = 0;
    // residual model: measured pre-gate amplitudes
    pkAmpMeas.assign (maxPk, 0.0f);
    // spectral-gate target gain per peak (step 5 -> step 8)
    pkGateTarget.assign (maxPk, 1.0f);
    // updateRotors trig batches
    rotEff.assign (maxPk, 0.0f);
    rotAng.assign (maxPk, 0.0f);
    rotHop.assign (maxPk, 0.0f);
    rotSw.assign (maxPk, 0.0f);
    rotCw.assign (maxPk, 1.0f);
    rotSp.assign (maxPk, 0.0f);
    rotCp.assign (maxPk, 1.0f);
    rotDr.assign (maxPk, 0.0f);
    rotDi.assign (maxPk, 0.0f);
    rotE.assign (maxPk, 0.0f);
    rotLock.assign (maxPk, 1.0f);   // quantization lock scale (1 = untouched)
    // step-4 pass-1b leakage-correction scratch
    pkModRe.assign (static_cast<size_t> (M + 2), 0.0f);
    pkModIm.assign (static_cast<size_t> (M + 2), 0.0f);
    pkOwnRe.assign (3 * maxPk, 0.0f);
    pkOwnIm.assign (3 * maxPk, 0.0f);
    pk2Freq.assign (maxPk, 0.0f);
    pk2Amp.assign (maxPk, 0.0f);
    pk2Cr.assign (maxPk, 0.0f);
    pk2Ci.assign (maxPk, 0.0f);
    pkActive.assign (maxPk, 0);
    pkActiveFlag.assign (maxPk, 0);
    pkRefine.assign (maxPk, 0);
    pkBuild2.assign (maxPk, 0);
    pkTightFlag.assign (maxPk, 0);

    buildCalibration();      // step-4 sub-bin tables: N-dependent, one-shot;
                             // 30 warm-bracketed bisection steps, ~20 ms at N = 32768
    buildLongKernel();       // step-4 pass-1b leakage-correction kernel (long window)
    prepareLowBand();        // optional sub-cut long-window analyser (small N / Auto)

    prepareShortAnalysis();
    prepareNoise();

    for (int c = 0; c < nCh; ++c)
    {
        auto& ch = chan[static_cast<size_t> (c)];
        ch = std::make_unique<Channel>();
        ch->buf.assign (static_cast<size_t> (bufSize), 0.0f);
        ch->bank.init (kMaxPartials);
        ch->trkFreq.assign (kMaxPartials, 0.0f);
        ch->renderFreq.assign (kMaxPartials, 0.0f);   // rendered Hz view field
        ch->frameFreq.assign (kMaxPartials, 0.0f);     // frame-hold endpoints
        ch->frameFreqPrev.assign (kMaxPartials, 0.0f);
        ch->imgCorr.assign (kMaxPartials, 0.0f);       // pending held phase correction
        ch->imgCorrHopsLeft = 0;
        ch->prevEffC.assign (kMaxPartials, 0.0f);
        ch->prevEffC2.assign (kMaxPartials, 0.0f);   // cubic glide history
        ch->glideAng.assign (static_cast<size_t> (kMaxPartials * kPitchGlideSegments), 0.0f);
        ch->glideRr.assign (static_cast<size_t> (kMaxPartials * kPitchGlideSegments), 1.0f);
        ch->glideRi.assign (static_cast<size_t> (kMaxPartials * kPitchGlideSegments), 0.0f);
        ch->glideSlots.assign (kMaxPartials, 0);
        ch->glideCount = 0;
        ch->alive.assign (kMaxPartials, 0);
        ch->matched.assign (kMaxPartials, 0);
        ch->dying.assign (kMaxPartials, 0);
        ch->dyingTauHops.assign (kMaxPartials, 0.0f);
        ch->dyingAmp0.assign (kMaxPartials, 0.0f);
        ch->dyingElapsed.assign (kMaxPartials, 0.0f);
        ch->relActive.assign (kMaxPartials, 0);
        ch->relTarget.assign (kMaxPartials, 0.0f);
        ch->relTauHops.assign (kMaxPartials, 0.0f);
        ch->slotRank.assign (kMaxPartials, 0);
        ch->slotRefAmp.assign (kMaxPartials, 0.0f);
        ch->slotRefFreq.assign (kMaxPartials, 0.0f);
        ch->slotGhost.assign (kMaxPartials, 0);   // display metadata
        ch->slotGhostKey.assign (kMaxPartials, -1);   // blur ghost identity
        ch->ghostQr.assign (kMaxPartials, 1.0f);  // blur ghost stereo image
        ch->ghostQi.assign (kMaxPartials, 0.0f);
        ch->ghostQOk.assign (kMaxPartials, 0);
        ch->birthGen.assign (kMaxPartials, 0u);   // UI identity only
        ch->order.assign (kMaxPartials, 0);
        ch->newOrder.assign (kMaxPartials, 0);
        ch->bandRms.assign (bandLoBin.size() + 8, 0.0f);
        ch->envSlow.assign (static_cast<size_t> (nEnv + 1), 0.0f);
        ch->envBelow.assign (static_cast<size_t> (nEnv + 1), 0);
        ch->gateGain.assign (kMaxPartials, 1.0f);   // open (no gate)
        // step-8 staging of the channel's step-1..7 peak list (M peaks max)
        ch->npPeaks = 0;
        ch->stFreq.assign (maxPk, 0.0f);
        ch->stAmp.assign (maxPk, 0.0f);
        ch->stCr.assign (maxPk, 0.0f);
        ch->stCi.assign (maxPk, 0.0f);
        ch->stGate.assign (maxPk, 1.0f);
        ch->stEnvGain.assign (static_cast<size_t> (nEnv + 1), 1.0f);
        ch->stBand.assign (maxPk, -1);
        ch->stSlot.assign (maxPk, -1);
        ch->stBorn.assign (maxPk, 0);
        ch->stGhost.assign (maxPk, 0);
        ch->stGhostKey.assign (maxPk, -1);
        ch->stLow.assign (maxPk, 0);
        ch->stGrid.assign (maxPk, 0.0f);
        ch->imgCr.assign (kMaxPartials, 1.0f);
        ch->imgCi.assign (kMaxPartials, 0.0f);
        ch->imgOk.assign (kMaxPartials, 0);
        ch->imgSinceWrite.assign (kMaxPartials, 0);
        ch->imgRefSlot.assign (kMaxPartials, -1);
        ch->imgRefBirth.assign (kMaxPartials, 0u);
        ch->noise.init (ringSize);
        // Phase-decorrelation stream: seeded from the engine seed AND the channel index so it is
        // deterministic per seed (same seed -> same jitter) yet independent per channel (L != R).
        ch->phaseRng = static_cast<uint32_t> (seed) * 2654435761u + 0x9E3779B9u * static_cast<uint32_t> (c + 1) + 1u;
        // Clone spread: the per-slot detune is mirrored per channel, so a mono input's
        // L and R clones detune in opposite directions (identical at cloneSpread 0).
        ch->cloneSign = (c == 0) ? 1.0f : -1.0f;
    }
}

// Hop-rate ring storage. The display path keeps a per-channel selection (the ring then
// holds ~5 MB at every bank cap); the diagnostic tap must see the full live bank, so its
// line capacity is kMaxPartials per channel. Called from allocate and from
// setHopTapForTest (message thread, before rendering).
void SpectralEngine::allocatePartialFrameStorage()
{
    partialFrameLinesPerChannel = diagHopTap ? kMaxPartials
                                             : std::min (kPartialFrameDisplayLines, kMaxPartials);
    partialFrameLineCap = partialFrameLinesPerChannel * kMaxChannels;
    partialFrames = std::make_unique<PartialFrame[]> (kPartialFrameCapacity);
    partialFrameLines = std::make_unique<PartialFrameLine[]> (
        static_cast<size_t> (kPartialFrameCapacity) * static_cast<size_t> (partialFrameLineCap));
    for (int i = 0; i < kPartialFrameCapacity; ++i)
        partialFrames[static_cast<size_t> (i)].lines =
            partialFrameLines.get() + static_cast<size_t> (i) * static_cast<size_t> (partialFrameLineCap);
}

void SpectralEngine::prepare (double sampleRate, int numChannels, int fftSize, double maxZone,
                              int newHopDivisor)
{
    pending.reset();   // a full re-prepare discards any uncommitted FFT-size change
    fs = sampleRate > 0.0 ? sampleRate : 48000.0;
    nCh = std::max (1, std::min (kMaxChannels, numChannels));
    maxZoneSeconds = maxZone > 0.0 ? maxZone : 30.0;
    hopDivisor = newHopDivisor > 0 ? newHopDivisor : kHopDivisor;
    detune.assign (kMaxPartials, 0.0f);
    setSeed (seed, true);
    if (fftSize <= 0) fftSize = autoFFTSize (fs);   // 0 (or negative) == "Auto"
    allocate (fftSize);
    writeCount = 0;
    outCount = 0;
    resetSynth();
}

// Mid-playback FFT-size change, split so the audio thread never waits for
// the expensive part. buildFftChange() constructs the complete new N-dependent state in a
// scratch engine on the calling (message) thread while audio keeps rendering the old state;
// commitFftChange() swaps it in under the plugin's brief audio lock. reprepare() is the
// single-threaded convenience form (prepare + commit) used by the offline tests.
void SpectralEngine::buildFftChange (int fftSize)
{
    buildFftChange (fftSize, bankSize, residual, seed, hopDivisor);   // single-threaded callers only
}

void SpectralEngine::buildFftChange (int fftSize, int newHopDivisor)
{
    buildFftChange (fftSize, bankSize, residual, seed, newHopDivisor);
}

void SpectralEngine::buildFftChange (int fftSize, int newBankSize, float newResidual, int newSeed)
{
    buildFftChange (fftSize, newBankSize, newResidual, newSeed, hopDivisor);
}

void SpectralEngine::buildFftChange (int fftSize, int newBankSize, float newResidual, int newSeed,
                                     int newHopDivisor)
{
    // Nothing the audio thread reads is modified here: no lock is needed (or wanted - the
    // whole point is that the calibration table / FFT tables / buffers are built off the
    // audio thread). The input history is copied at commit time, when the audio thread is
    // excluded.
    auto next = std::make_unique<SpectralEngine>();
    next->fs = fs;
    next->nCh = nCh;
    next->maxZoneSeconds = maxZoneSeconds;
    next->seed = newSeed;
    next->bankSize = newBankSize;
    next->residual = newResidual;
    next->hopDivisor = newHopDivisor > 0 ? newHopDivisor : kHopDivisor;
    next->diagHopTap = diagHopTap;   // an offline tap survives an FFT-size change
    next->prepare (fs, nCh, fftSize, maxZoneSeconds, next->hopDivisor);
    pending = std::move (next);
}

void SpectralEngine::commitFftChange()
{
    if (pending == nullptr)
        return;

    // From here to the end the caller holds the audio lock: the recent input history is
    // copied into the new ring buffers (the only O(history) work) and the state is swapped
    // (O(1) member moves). The old N-dependent state is freed by the move assignment.
    std::unique_ptr<SpectralEngine> next = std::move (pending);

    for (int c = 0; c < nCh; ++c)
    {
        auto& nb = next->chan[static_cast<size_t> (c)]->buf;
        const auto& ob = chan[static_cast<size_t> (c)]->buf;
        const int64_t oldMask = static_cast<int64_t> (ob.size()) - 1;
        const int64_t K = std::min<int64_t> (writeCount, static_cast<int64_t> (nb.size()));
        const int64_t start = writeCount - K;
        for (int64_t i = start; i < writeCount; ++i)
            nb[static_cast<size_t> (i & next->mask)] = ob[static_cast<size_t> (i & oldMask)];
    }
    next->writeCount = writeCount;
    next->outCount = outCount;

    *this = std::move (*next);   // swap the N-dependent state in
    next.reset();                // frees the moved-from scratch shell
    resetSynth();                // clears the (stale) synthesis state and re-syncs the playhead
}

void SpectralEngine::reprepare (int fftSize)
{
    // Mid-playback FFT-size change: preserve the input history and the playhead.
    buildFftChange (fftSize);
    commitFftChange();
}

int SpectralEngine::autoFFTSize (double sampleRate)
{
    const double fsr = sampleRate > 0.0 ? sampleRate : 48000.0;
    const double target = kWindowSeconds * fsr;   // keep the analysis window ~constant in time
    int order = 8;                                // 256
    // Auto keeps the 42.6 ms window, so it caps at 8192; 16384/32768 remain selectable
    // explicitly (the reference's maximum stable size is 32768).
    while (order < 13 && (1 << order) < target) ++order;   // cap at 8192
    return 1 << order;
}

void SpectralEngine::resetSynth()
{
    dyingReclaims = 0;
    imageLockApplied = imageLockSkipped = 0;
    imageLockQWarmSkipped = 0;
    imageLockWorst = ImageLockTraceEvent();
    imageLockWrites.clear();
    for (auto& h : imageLockRatioHist) h = 0;
    for (int c = 0; c < 2; ++c)
        for (int b = 0; b < 3; ++b) imageLockPeaks[c][b] = 0;
    for (int b = 0; b < 3; ++b)
    {
        imageLockMatched[b] = 0;
        imageLockBandApplied[b] = 0;
        imageLockBandSkipped[b] = 0;
    }
    for (int c = 0; c < nCh; ++c)
    {
        auto& ch = *chan[static_cast<size_t> (c)];
        ch.bank.clear();
        std::fill (ch.alive.begin(), ch.alive.end(), static_cast<uint8_t> (0));
        std::fill (ch.matched.begin(), ch.matched.end(), static_cast<uint8_t> (0));
        std::fill (ch.dying.begin(), ch.dying.end(), static_cast<uint8_t> (0));
        std::fill (ch.dyingTauHops.begin(), ch.dyingTauHops.end(), 0.0f);
        std::fill (ch.dyingAmp0.begin(), ch.dyingAmp0.end(), 0.0f);
        std::fill (ch.dyingElapsed.begin(), ch.dyingElapsed.end(), 0.0f);
        std::fill (ch.relActive.begin(), ch.relActive.end(), static_cast<uint8_t> (0));
        std::fill (ch.relTarget.begin(), ch.relTarget.end(), 0.0f);
        std::fill (ch.relTauHops.begin(), ch.relTauHops.end(), 0.0f);
        std::fill (ch.slotRank.begin(), ch.slotRank.end(), 0);
        std::fill (ch.slotRefAmp.begin(), ch.slotRefAmp.end(), 0.0f);
        std::fill (ch.slotRefFreq.begin(), ch.slotRefFreq.end(), 0.0f);
        std::fill (ch.slotGhost.begin(), ch.slotGhost.end(), static_cast<uint8_t> (0));
        std::fill (ch.ghostQOk.begin(), ch.ghostQOk.end(), static_cast<uint8_t> (0));
        // A reset ends every displayed trace: bumping the per-slot birth
        // generation makes the UI treat any later partial as a new identity.
        for (auto& g : ch.birthGen) ++g;
        std::fill (ch.prevEffC.begin(), ch.prevEffC.end(), 0.0f);
        std::fill (ch.prevEffC2.begin(), ch.prevEffC2.end(), 0.0f);
        std::fill (ch.glideRr.begin(), ch.glideRr.end(), 1.0f);
        std::fill (ch.glideRi.begin(), ch.glideRi.end(), 0.0f);
        std::fill (ch.glideAng.begin(), ch.glideAng.end(), 0.0f);
        ch.glideCount = 0;
        std::fill (ch.trkFreq.begin(), ch.trkFreq.end(), 0.0f);
        std::fill (ch.renderFreq.begin(), ch.renderFreq.end(), 0.0f);
        std::fill (ch.frameFreq.begin(), ch.frameFreq.end(), 0.0f);
        std::fill (ch.frameFreqPrev.begin(), ch.frameFreqPrev.end(), 0.0f);
        ch.lockPSmooth = 1.0f;   // re-seed the smoothed pitch-lock factor
        ch.lockPInit = false;
        ch.lockSSmooth = 1.0f;   // and the smoothed unit-speed factor
        ch.lockSInit = false;
        std::fill (ch.bandRms.begin(), ch.bandRms.end(), 0.0f);
        std::fill (ch.envSlow.begin(), ch.envSlow.end(), 0.0f);
        std::fill (ch.envBelow.begin(), ch.envBelow.end(), 0);
        std::fill (ch.gateGain.begin(), ch.gateGain.end(), 1.0f);
        std::fill (ch.imgOk.begin(), ch.imgOk.end(), static_cast<uint8_t> (0));
        std::fill (ch.imgSinceWrite.begin(), ch.imgSinceWrite.end(), 0);
        std::fill (ch.imgRefSlot.begin(), ch.imgRefSlot.end(), -1);
        std::fill (ch.imgRefBirth.begin(), ch.imgRefBirth.end(), 0u);
        std::fill (ch.imgCorr.begin(), ch.imgCorr.end(), 0.0f);
        ch.imgCorrHopsLeft = 0;
        // the sub-cut tracker restarts with the synthesis state
        ch.lowValid = false;
        ch.lowTick = 0;
        ch.lowStable = 0;
        ch.lowMiss = 0;
        ch.lowHz = ch.lowAmp = 0.0f;
        ch.lowCandHz = ch.lowCandAmp = 0.0f;
        ch.lowCenter = 0.0;
        ch.nearValid = false;
        ch.nearStable = 0;
        ch.nearMiss = 0;
        ch.nearHz = ch.nearCandHz = ch.nearCandAmp = 0.0f;
        ch.orderCount = 0;
        ch.noise.clear();
        ch.comp = 1.0f;
        ch.compInit = false;
        ch.loopCount = roundUp8 (bankSize);
    }
    foldActive = false;   // no fold until the next hop's step 3 drops a peak
    stereoFixLatched = false;
    sharedLowValid = false;
    sharedLowHz = 0.0f;
    readPos = static_cast<double> (writeCount - 1 - latency);
    effSpeed = 1.0;
    dirWeight = 1.0f;
    dirInit = false;
    hopCounter = hop;   // analyse immediately
    combPhase = 0.0f;   // comb sweep restarts with the synthesis state
    // The first hop after a reset (and after a seek, which calls resetSynth) is a
    // tick: clear the global frame clock and force the next hold hop to run the full pipeline.
    holdHopCount = 0;
    holdActive = false;
    holdFramesValid = false;
    holdTickCount = 0;
    holdGridIndex = 0;
    holdGridValid = false;
}

// Audible locate within the retained input history. resetSynth clears the
// rotors and re-syncs the playhead to the latency edge; we then override that position
// with the requested sample (clamped to the same legal window). The tap epoch is bumped
// so the spectrograph drops traces from the old position instead of bridging it.
void SpectralEngine::seekToSample (int64_t sample) noexcept
{
    resetSynth();

    const int64_t latest = writeCount - 1;
    const int64_t oldest = std::max<int64_t> (0, latest - (int64_t) lagMax);
    const int64_t newest = std::max<int64_t> (oldest, latest - latency);
    const int64_t target = std::clamp<int64_t> (sample, oldest, newest);

    readPos = static_cast<double> (target);
    effSpeed = 0.0;           // advancePlayhead() measures the next hop's actual step
    hopCounter = hop;         // analyse the new position immediately
    partialEpoch = nextPartialEpoch();
    partialEpochIsSeek = true;
    partialSeekFrame = partialFrameWrite;
}

// A host start/locate resets to the latency edge exactly like resetSynth(), but the display
// must read the jump as a seek: the pre-locate trace is kept and the next tap frame
// re-anchors the column grid. The audio state is resetSynth()'s, unchanged.
void SpectralEngine::seekToLatest() noexcept
{
    resetSynth();
    partialEpoch = nextPartialEpoch();
    partialEpochIsSeek = true;
    partialSeekFrame = partialFrameWrite;
}

void SpectralEngine::setSeed (int newSeed, bool force)
{
    if (!force && newSeed == seed) return;
    seed = newSeed;
    std::mt19937 rng (static_cast<std::mt19937::result_type> (newSeed));
    std::uniform_real_distribution<float> dist (-1.0f, 1.0f);
    for (int i = 0; i < kMaxPartials; ++i)
        detune[static_cast<size_t> (i)] = dist (rng);
}

// ------------------------------------------------------------------ audio
// Inter-frame pitch. The tick wrote frameFreq (this frame's rendered target) and
// frameFreqPrev (the previous tick's target). Between ticks the model is frozen; only the
// rotor frequency follows the Interpolation mode:
//   Hold        : f = frameFreq                 (a zero-order hold -> a flat step per frame)
//   Glide       : f = lerp(prev, cur, progress) (a one-frame-delayed linear ramp -> a zigzag)
//   Smooth      : the smoothstep of the same endpoints
// This is the same frequency the tap publishes (renderFreq) and the rotor plays, so the
// spectrograph cannot show anything the audio is not doing.
void SpectralEngine::applyHeldPitch (Channel& ch, const Params& p, float progress, bool freezeAmp)
{
    const bool ramp = p.pitchGlide == PitchGlide::linear || p.pitchGlide == PitchGlide::cubic;
    float u = std::clamp (progress, 0.0f, 1.0f);
    if (p.pitchGlide == PitchGlide::cubic)
        u = u * u * (3.0f - 2.0f * u);
    const float invFs = static_cast<float> (1.0 / fs);
    const float minC = 5.0f * invFs;
    constexpr float maxC = 0.49f;

    for (int s = 0; s < ch.loopCount; ++s)
    {
        const size_t ss = static_cast<size_t> (s);
        if (freezeAmp)
            ch.bank.step[ss] = 0.0f;   // amplitudes hold between ticks
        if (ch.alive[ss] == 0)
            continue;
        // A dying slot keeps the rotor increment and the render frequency it had at death:
        // the tail must be a constant pitch, not a glide between stale frame targets.
        if (ch.dying[ss])
            continue;
        const float cur = ch.frameFreq[ss];
        float f = cur;
        if (ramp)
            f = ch.frameFreqPrev[ss] + (cur - ch.frameFreqPrev[ss]) * u;
        if (f <= 0.0f)
            continue;
        const float fC = std::clamp (f * invFs, minC, maxC);
        float sn, cs;
        fastSinCos (kTwoPi * fC, sn, cs);
        ch.bank.rr[ss] = cs;
        ch.bank.ri[ss] = sn * dirWeight;   // reverse keeps the increment conjugated
        ch.renderFreq[ss] = f;
        // A tick's measured phase/image correction is spread over the held hops: rotate this
        // hop's increment by the remaining slice instead of stepping the rotor state, so the
        // waveform is continuous and the correction lands by the end of the frame.
        const float corrLeft = ch.imgCorr[ss];
        if (ch.imgCorrHopsLeft > 0 && (corrLeft > 0.0f || corrLeft < 0.0f))
        {
            const float slice = corrLeft / static_cast<float> (std::max (1, ch.imgCorrHopsLeft));
            float sn2, cs2;
            fastSinCos (slice / static_cast<float> (hop), sn2, cs2);
            const float rr0 = ch.bank.rr[ss], ri0 = ch.bank.ri[ss];
            ch.bank.rr[ss] = rr0 * cs2 - ri0 * sn2;
            ch.bank.ri[ss] = rr0 * sn2 + ri0 * cs2;
            ch.imgCorr[ss] = corrLeft - slice;
        }
    }
    if (ch.imgCorrHopsLeft > 0)
        --ch.imgCorrHopsLeft;
}

// Per-hop release envelope (the output clock). The frame hold freezes the analysis model,
// births/deaths and amplitude targets at its ticks; the release is the one continuous
// output-time process on top of that, so its time constant is the dial's time at every hold
// division. It runs on the tick hop too, after applyHeldPitch has zeroed the held steps, so
// a dying or releasing slot keeps a non-zero step while every other slot holds.
void SpectralEngine::applyReleaseStage (Channel& ch, const Params& p)
{
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wfloat-equal"
#endif
    if (p.release == 0.0f)
        return;   // the original one-hop path, bit-identical
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

    auto& bank = ch.bank;
    const float invHop = 1.0f / static_cast<float> (hop);
    const int scanTo = std::max (ch.loopCount, roundUp8 (bankSize));
    int newLoop = 8;   // bank.render() needs a multiple of 8
    for (int i = 0; i < scanTo; ++i)
    {
        const size_t si = static_cast<size_t> (i);
        if (ch.alive[si] == 0)
        {
            // A slot outside the live set can still be finishing the release-0 one-hop fade
            // (a bank-size change). Keep it rendered exactly as trackPartials set it up.
            if (std::fabs (bank.amp[si]) >= 1.0e-4f)
                newLoop = std::max (newLoop, roundUp8 (i + 1));
            continue;
        }
        newLoop = std::max (newLoop, roundUp8 (i + 1));
        if (ch.dying[si])
        {
            // Exponential dying tail, one output hop per step. It ends ~60 dB below the level
            // the partial had while alive, with the absolute floor and 7-tau cap documented
            // on kDyingCleanupGain. The per-hop step is a short linear segment of the
            // exponential, the same construction the tracked release uses.
            const float tauH = std::max (ch.dyingTauHops[si], 1.0e-3f);
            const float a0 = bank.amp[si];
            const float a1 = a0 * std::exp (-1.0f / tauH);
            ch.dyingElapsed[si] += 1.0f;
            const float floorA = std::max (kDyingCleanupFloor,
                                           kDyingCleanupGain * ch.dyingAmp0[si]);
            if (std::fabs (a1) < floorA || ch.dyingElapsed[si] >= kDyingMaxTaus * tauH)
            {
                ch.dying[si] = 0;
                ch.alive[si] = 0;
                bank.amp[si] = 0.0f;
                bank.step[si] = 0.0f;
                continue;
            }
            bank.step[si] = (a1 - a0) * invHop;
        }
        else if (ch.relActive[si])
        {
            // Live release: approach the target stored at the tick with the per-hop
            // exponential. The target is frozen between ticks, so a coarse hold cannot
            // stretch or re-shape the decay.
            const float tauH = std::max (ch.relTauHops[si], 1.0e-3f);
            const float a0 = bank.amp[si];
            const float a1 = ch.relTarget[si] + (a0 - ch.relTarget[si]) * std::exp (-1.0f / tauH);
            bank.step[si] = (a1 - a0) * invHop;
        }
    }
    ch.loopCount = std::min (newLoop, kMaxPartials);
}

void SpectralEngine::renderSample (const Params& p, float* wetOut)
{
    if (hopCounter >= hop)
    {
        const int64_t latest = writeCount - 1;

        // sines: analysis centred on the playhead position at the END of this hop
        double center = readPos + static_cast<double> (hop - 1) * effSpeed;
        // Reverse playback: use the SAME analysis frames as forward playback.
        // The forward frame grid is anchored to the input's sample 0 (frames at content
        // k*hop + hop - 1); the backward traversal's hop grid is anchored to the end of the
        // history instead, so its centres land on a different phase (off by n mod hop) and
        // the two directions would analyse frames no forward render ever used - which, for
        // impulse material, means a different (chaotic) subset of a flat spectrum per frame
        // and a smeared transient. Shift the centre back onto the forward grid. The shift is
        // constant for a constant speed (it is derived from the centre's integer phase, the
        // fractional part is preserved), so it cannot introduce hop-rate jitter; the
        // remaining constant offset is a pure delay, which the reverse comparison in
        // section 3c of run_tests.cpp absorbs with its best-lag search. effSpeed >= 0
        // (every default/forward render) is untouched.
        if (effSpeed < 0.0)
        {
            const double g = static_cast<double> (hop);
            double ip;
            const double fp = std::modf (center, &ip);
            double phase = std::fmod (ip, g);
            if (phase < 0.0) phase += g;
            double delta = (g - 1.0) - phase;
            if (delta > 0.5 * g)  delta -= g;
            if (delta < -0.5 * g) delta += g;
            center = ip + fp + delta;
        }
        center = std::min (center, static_cast<double> (latest - M - 1));

        // residual: its overlap-add frame starts at the CURRENT output sample, so it is
        // analysed 1 hop ahead of the sine frame (2 hops ahead of the read position) - the
        // closest the model can get to the synthesis instant (see updateNoise).
        double nCenter = readPos + static_cast<double> (2 * hop) * effSpeed;
        nCenter = std::min (nCenter, static_cast<double> (latest - sM - 2));

        // Spectral comb pattern motion: advance the shared phase ONCE per hop
        // (before the per-channel analysis), so L and R use the same notch pattern and the
        // result is deterministic. This is the notch-pattern phase now, not a rotor rotation.
        if (p.combSweep > 0.0f && p.combRate > 0.0f)
        {
            combPhase += kTwoPi * p.combRate * static_cast<float> (hop) / static_cast<float> (fs);
            combPhase = std::fmod (combPhase, kTwoPi);
        }

        // Rotor direction for this hop, from the requested transport direction. Crossing
        // 0 % reverses the playhead. Flipping only the rotor's rotation sign while keeping
        // its state would make the output's slope jump (audible click); conjugating every
        // rotor state and then rotating the other way is EXACTLY continuous in the rendered
        // real signal (Re(conj z * conj r) == Re(z * r)), so the reversal is click-free and
        // needs no fade. The first hop after a reset seeds the direction, so a constant speed
        // is unchanged. Uses the requested speed, not the measured effSpeed: at the
        // end-of-history clamp effSpeed jumps to exactly +1 while the transport is reverse.
        {
            const bool wantReverse = p.speed < 0.0f;
            if (! dirInit)
            {
                dirWeight = wantReverse ? -1.0f : 1.0f;
                dirInit = true;
            }
            else if (wantReverse != (dirWeight < 0.0f))
            {
                for (int c = 0; c < nCh; ++c)
                {
                    auto& ch = *chan[static_cast<size_t> (c)];
                    for (auto& z : ch.bank.zi) z = -z;
                    // Dying slots keep their increment frozen (updateRotors skips them), so
                    // conjugate it too; live slots recompute theirs this hop.
                    for (auto& r : ch.bank.ri) r = -r;
                }
                dirWeight = wantReverse ? -1.0f : 1.0f;
            }
        }

        // Default speed and unit-speed-like hops keep the original per-channel
        // order (steps 1-7 -> 8 -> 9), so the default render is bit-identical and costs the
        // same. Only a non-unit speed with correlated playhead content (and no deliberate
        // channel divergence) takes the two-pass order below: both channels' analyses first
        // (each peak list staged in its Channel, shared scratch), then the common-frequency
        // coupling (step 7b), then each rotor update (step 8) and finally the relative-phase
        // image lock (step 8b).
        //
        // The frame hold gates the WHOLE update: every hold period is a tick
        // that runs this block unchanged; the hops in between skip it and only re-install the
        // interpolated pitch (applyHeldPitch below). timeQuant == 0 always ticks, so the
        // default path is exactly the original code. The period is a musical division
        // recomputed from the host tempo every hop.
        const int holdIndex = std::clamp (p.timeQuant, 0, kHoldDivisions);
        const bool holdOn = holdIndex > 0;
        const int holdPeriodHops = holdOn ? holdPeriodHopsFor (holdIndex, p.bpm, fs, hop) : 0;
        bool tick = true;
        float interp = 0.0f;
        if (holdOn)
        {
            if (p.transportFollow)
            {
                // Host-referenced clock: tick at the first output hop at or after each
                // musical division boundary. The grid is evaluated from the host position
                // every hop, so rounding never accumulates and a loop/locate re-anchors
                // immediately (the grid index jumps -> a tick).
                double gridPos;
                if (p.transportPpqValid)
                    gridPos = p.transportPpq / holdBeatsPerDivision (holdIndex);
                else
                {
                    const double beats = p.transportSample / fs
                                       * (static_cast<double> (p.bpm > 0.0f ? p.bpm : 120.0f) / 60.0);
                    gridPos = beats / holdBeatsPerDivision (holdIndex);
                }
                const int64_t grid = static_cast<int64_t> (std::floor (gridPos + 1.0e-9));
                const bool boundary = !holdGridValid || grid != holdGridIndex || !holdActive;
                holdGridIndex = grid;
                holdGridValid = true;
                holdActive = true;
                tick = boundary;
                if (boundary)
                    holdHopCount = 0;
                else
                    interp = holdPeriodHops > 1
                        ? static_cast<float> (holdHopCount) / static_cast<float> (holdPeriodHops)
                        : 0.0f;
            }
            else if (!holdActive)
            {
                // First hold hop after enable/reset/seek: a full tick.
                holdGridValid = false;
                holdActive = true;
                holdFramesValid = false;
                holdHopCount = 0;
                tick = true;
                interp = 0.0f;
            }
            else if (holdHopCount >= holdPeriodHops)
            {
                holdGridValid = false;
                tick = true;
                interp = 0.0f;
                holdHopCount -= holdPeriodHops;
                if (holdHopCount < 0) holdHopCount = 0;
            }
            else
            {
                holdGridValid = false;
                tick = false;
                interp = holdPeriodHops > 1
                    ? static_cast<float> (holdHopCount) / static_cast<float> (holdPeriodHops)
                    : 0.0f;
            }
        }
        else
        {
            holdActive = false;
            holdFramesValid = false;
            holdHopCount = 0;
            holdGridValid = false;
        }

        if (tick)
        {
            // A tick replaces the held model; any pending phase correction from the previous
            // frame is superseded (the fresh measurement provides the new target). The new
            // correction will be spread over the coming held hops.
            if (holdOn)
            {
                for (int c = 0; c < nCh; ++c)
                {
                    auto& ch = *chan[static_cast<size_t> (c)];
                    std::fill (ch.imgCorr.begin(), ch.imgCorr.end(), 0.0f);
                    ch.imgCorrHopsLeft = std::min (holdPeriodHops, kHoldImageSpreadHops);
                }
            }
            const bool stereoFix = (nCh == 2) && stereoFixApplies (p);
            if (!stereoFix)
            {
                for (int c = 0; c < nCh; ++c)
                {
                    auto& ch = *chan[static_cast<size_t> (c)];
                    analyseFrame (ch, center, p, false);
                    updateRotors (ch, ch.npPeaks, p);
                    updateNoise (ch, ch.npPeaks, center, nCenter, p);
                }
                // The measured partials are phase-locked at unit speed, so their image
                // is already right; the free-running blur ghosts need the explicit ghost image lock.
                if (nCh == 2 && p.blurAmount > 0.0f)
                    lockBlurGhostImage (*chan[0], *chan[1]);
            }
            else
            {
                for (int c = 0; c < nCh; ++c)
                {
                    auto& ch = *chan[static_cast<size_t> (c)];
                    analyseFrame (ch, center, p, true);
                    updateNoise (ch, ch.npPeaks, center, nCenter, p);
                }
                if (! diagNoStereoCouple)
                    coupleStereoFrequencies (*chan[0], *chan[1], p);
                for (int c = 0; c < nCh; ++c)
                {
                    auto& ch = *chan[static_cast<size_t> (c)];
                    restorePeaks (ch);
                    updateRotors (ch, ch.npPeaks, p);
                }
                if (! diagNoImageLock)
                    lockStereoImage (*chan[0], *chan[1], p);
            }
            if (holdOn)
            {
                holdFramesValid = true;   // this tick's targets are the new "current" frame
                ++holdTickCount;          // test-only clock
            }
        }

        // Between ticks the model is frozen; only the rendered pitch moves. This
        // runs on the tick hop too, so the inter-frame ramp starts exactly at the previous
        // frame's target (a continuous one-frame-delayed glide) instead of jumping to the
        // fresh measurement for one hop.
        if (holdOn)
            for (int c = 0; c < nCh; ++c)
                applyHeldPitch (*chan[static_cast<size_t> (c)], p, interp, !tick);

        // The release is the output-time process on top of the (possibly held) model: it runs
        // every hop, after the hold stage and before the bank renders, so its time constant is
        // the release dial's time at any hold division. release == 0 skips it entirely.
        if (p.release > 0.0f)
            for (int c = 0; c < nCh; ++c)
                applyReleaseStage (*chan[static_cast<size_t> (c)], p);

        // Publish the live partials at ~250 Hz for the spectrograph (every hop in the offline
        // diagnostic tap mode). This is a read-only tap of the state just computed (or held);
        // no audio value is touched.
        {
            const bool tapThis = diagHopTap
                || (partialFrameHop % static_cast<uint64_t> (std::max (1, partialFrameStride))) == 0;
            ++partialFrameHop;
            if (tapThis)
                // In transport follow the tap is stamped with the host sample time of this
                // output hop, so the spectrograph's content and the held steps land at the
                // same host time as the audible wet (latency-corrected). Free-run keeps the
                // analysis-centre content time.
                publishPartialFrame (p.transportFollow ? p.transportSample : center);
        }

        hopCounter = 0;
        // Advance the frame clock by one output hop (the period is recomputed
        // from the hold division and the host tempo every hop).
        if (holdOn)
            ++holdHopCount;
    }
    ++hopCounter;

    // Glide / Smooth: the rotor increment changes at the sub-block boundaries of
    // the hop, while the rotor state itself stays continuous (only the increment changes).
    // `hopCounter - 1` is the sample index inside the hop; updateRotors installed segment 0
    // in bank.rr/ri, so segment k (k >= 1) is installed just before sample index k*hop/S.
    // The list is empty on the default hold path unless the image lock front-loads its phase
    // correction there, so the default render is bit-identical.
    // A frame-held hop uses a single interpolated increment, so the per-hop sub-block glide
    // is bypassed while the hold is on.
    if (p.timeQuant == 0 && hopCounter > 1)
    {
        const int idx = hopCounter - 1;
        if (idx % (hop / kPitchGlideSegments) == 0)
        {
            const int k = idx / (hop / kPitchGlideSegments);
            if (k > 0 && k < kPitchGlideSegments)
                for (int c = 0; c < nCh; ++c)
                {
                    auto& ch = *chan[static_cast<size_t> (c)];
                    for (int gi = 0; gi < ch.glideCount; ++gi)
                    {
                        const int sl = ch.glideSlots[static_cast<size_t> (gi)];
                        const size_t at = static_cast<size_t> (sl * kPitchGlideSegments + k);
                        ch.bank.rr[static_cast<size_t> (sl)] = ch.glideRr[at];
                        ch.bank.ri[static_cast<size_t> (sl)] = ch.glideRi[at];
                    }
                }
        }
    }

    for (int c = 0; c < nCh; ++c)
    {
        auto& ch = *chan[static_cast<size_t> (c)];
        float s = ch.bank.render (ch.loopCount, p.phaseDecorrelation);
        if (ch.noise.live)
            s += ch.noise.pop (outCount);
        wetOut[c] = s;
    }
    ++outCount;

    advancePlayhead (static_cast<double> (p.speed));
}

// -------------------------------------------------------------- playhead
void SpectralEngine::advancePlayhead (double speed) noexcept
{
    const int64_t latest = writeCount - 1;
    const double before = readPos;

    readPos += speed;

    // keep the playhead inside [latest - lagMax, latest - latency] (relative to the NEXT write)
    // (the far limit is the oldest recorded sample, or lagMax once more than that is recorded)
    const double lagNext = static_cast<double> (latest + 1) - readPos;
    const double lagCap = std::max (static_cast<double> (latency), std::min (lagMax, static_cast<double> (latest + 1)));
    if (lagNext < static_cast<double> (latency))
        readPos = static_cast<double> (latest + 1 - latency);
    else if (lagNext > lagCap)
        readPos = static_cast<double> (latest + 1) - lagCap;

    effSpeed = readPos - before;
}

// Hop-rate UI tap. Called at the end of a hop from renderSample, on the audio
// thread (which holds the plugin's engine lock). Writes only the read-only ring and its
// display-selection scratch; no DSP state is modified.
void SpectralEngine::publishPartialFrame (double center) noexcept
{
    if (partialFrames == nullptr || partialFrameLines == nullptr)
        return;

    PartialFrame& f = partialFrames[partialFrameWrite % static_cast<uint64_t> (kPartialFrameCapacity)];
    f.time = center / fs;
    int n = 0;
    const int cap = partialFrameLineCap;

    for (int c = 0; c < nCh; ++c)
    {
        const auto& ch = *chan[static_cast<size_t> (c)];

        if (diagHopTap)
        {
            // Offline diagnostic: every live partial, every hop (the frame lines are sized
            // to the full bank in this mode).
            for (int s = 0; s < ch.loopCount && n < cap; ++s)
            {
                if (ch.alive[static_cast<size_t> (s)] == 0)
                    continue;
                const float amp = ch.bank.amp[static_cast<size_t> (s)];
                const float hz  = ch.renderFreq[static_cast<size_t> (s)];
                if (hz <= 0.0f) continue;
                // The hop-rate diagnostic tap keeps silent slots so an external per-hop
                // statistics reader sees the real alive/birth/death sequence.
                f.lines[n++] = PartialFrameLine {
                    partialKey (c, s, ch.birthGen[static_cast<size_t> (s)]), hz, amp,
                    ch.dying[static_cast<size_t> (s)] != 0,
                    static_cast<int> (ch.slotGhost[static_cast<size_t> (s)]) };
            }
            continue;
        }

        // Display path: keep the strongest lines of this channel. The bank itself is
        // unchanged; only the drawn selection is bounded, so the ring stays ~5 MB.
        int m = 0;
        for (int s = 0; s < ch.loopCount; ++s)
        {
            if (ch.alive[static_cast<size_t> (s)] == 0)
                continue;
            const float amp = ch.bank.amp[static_cast<size_t> (s)];
            const float hz  = ch.renderFreq[static_cast<size_t> (s)];
            if (hz <= 0.0f || amp <= 1.0e-6f) continue;
            publishScratch[static_cast<size_t> (m++)] = PartialFrameLine {
                partialKey (c, s, ch.birthGen[static_cast<size_t> (s)]), hz, amp,
                ch.dying[static_cast<size_t> (s)] != 0,
                static_cast<int> (ch.slotGhost[static_cast<size_t> (s)]) };
        }
        const int keep = std::min (m, partialFrameLinesPerChannel);
        if (keep < m)
            std::nth_element (publishScratch.begin(), publishScratch.begin() + keep,
                              publishScratch.begin() + m,
                              [] (const PartialFrameLine& a, const PartialFrameLine& b)
                              { return a.amp > b.amp; });
        for (int j = 0; j < keep && n < cap; ++j)
            f.lines[n++] = publishScratch[static_cast<size_t> (j)];
    }
    f.count = n;
    ++partialFrameWrite;
}

void SpectralEngine::setHopTapForTest (bool on)
{
    if (diagHopTap == on)
        return;
    diagHopTap = on;
    if (partialFrames == nullptr)
        return;
    // The full-bank tap needs a larger per-frame line capacity. This is an offline,
    // message-thread switch: never call it while the audio thread is rendering.
    allocatePartialFrameStorage();
    partialFrameWrite = 0;
    partialSeekFrame = 0;
    partialFrameHop = 0;
}

int SpectralEngine::getLivePartialCountForTest (int channel) const noexcept
{
    if (channel < 0 || channel >= nCh || chan[static_cast<size_t> (channel)] == nullptr)
        return 0;
    const auto& ch = *chan[static_cast<size_t> (channel)];
    int n = 0;
    for (int s = 0; s < ch.loopCount; ++s)
        if (ch.alive[static_cast<size_t> (s)] != 0) ++n;
    return n;
}

int SpectralEngine::getCandidatePeakCountForTest (int channel) const noexcept
{
    if (channel < 0 || channel >= nCh || chan[static_cast<size_t> (channel)] == nullptr)
        return 0;
    return chan[static_cast<size_t> (channel)]->lastCandidatePeaks;
}

size_t SpectralEngine::getPartialFrameMemoryBytesForTest() const noexcept
{
    return static_cast<size_t> (kPartialFrameCapacity) * static_cast<size_t> (partialFrameLineCap)
         * sizeof (PartialFrameLine);
}

// Reader half of the tap. The caller holds the engine lock, so the audio thread
// is not writing while this copies. Only the caller's cursor is advanced.
void SpectralEngine::drainPartialFrames (uint64_t& cursor,
                                         std::vector<PartialLineView>& out) const
{
    if (partialFrames == nullptr)
    {
        cursor = 0;
        return;
    }

    const uint64_t w = partialFrameWrite;
    constexpr uint64_t cap = static_cast<uint64_t> (kPartialFrameCapacity);
    if (cursor > w)
        cursor = w;
    if (w - cursor > cap)
        cursor = w - cap;   // the reader fell behind; skip what has been overwritten

    for (uint64_t i = cursor; i < w; ++i)
    {
        const PartialFrame& f = partialFrames[i % cap];
        // Always publish the frame's TIME, even when the analysis found no
        // partials (a seek into silence). The UI keeps a recent-frame window and, after a
        // seek, needs a post-seek frame time to re-anchor its column grid; a zero-amplitude
        // marker carries the time and is ignored by the line builders (amp/hz == 0).
        if (f.count == 0)
        {
            out.push_back (PartialLineView { f.time, 0, 0.0f, 0.0f, false, 0 });
            continue;
        }
        for (int j = 0; j < f.count; ++j)
        {
            const auto& l = f.lines[static_cast<size_t> (j)];
            out.push_back (PartialLineView { f.time, l.key, l.hz, l.amp, l.dying, l.ghost });
        }
    }
    cursor = w;
}

// ------------------------------------------------------------ frame load
void SpectralEngine::copyRange (const Channel& ch, int64_t start, int count, float* dst) const noexcept
{
    const int64_t latest = writeCount - 1;
    int done = 0;
    int64_t a = start;
    while (done < count)
    {
        if (a < 0)
        {
            const int n = static_cast<int> (std::min<int64_t> (count - done, -a));
            std::memset (dst + done, 0, static_cast<size_t> (n) * sizeof (float));
            a += n; done += n;
            continue;
        }
        if (a > latest)
        {
            std::memset (dst + done, 0, static_cast<size_t> (count - done) * sizeof (float));
            break;
        }
        const int ix = static_cast<int> (a & mask);
        int n = std::min (count - done, bufSize - ix);
        n = static_cast<int> (std::min<int64_t> (n, latest - a + 1));
        std::memcpy (dst + done, ch.buf.data() + ix, static_cast<size_t> (n) * sizeof (float));
        a += n; done += n;
    }
}

// Loads n samples centred on `center`, multiplied by `win` (a window of length n that is
// symmetric around index n/2). interp selects how fractional positions are resolved:
// off (stepped, nearest integer sample) or linear or cubic (v4) interpolation.
void SpectralEngine::loadFrameN (const Channel& ch, double center, int n, const float* win, float* dst, Interp interp)
{
    const double base = std::floor (center);
    const float frac = static_cast<float> (center - base);
    const int64_t i0 = static_cast<int64_t> (base) - n / 2;

    copyRange (ch, i0 - 1, n + 3, tmp.data());

    const float* t = tmp.data();

    if (interp == Interp::off || frac < 1.0e-6f)
    {
        // "off" = the fast path: whole integer samples anchored at floor(center) -> the stepped sound
        for (int i = 0; i < n; ++i)
            dst[i] = t[i + 1] * win[i];
    }
    else if (interp == Interp::linear)
    {
        for (int i = 0; i < n; ++i)
            dst[i] = (t[i] * (1.0f - frac) + t[i + 1] * frac) * win[i];
    }
    else
    {
        const float t2 = frac * frac, t3 = t2 * frac;
        const float c0 = -0.5f * t3 + t2 - 0.5f * frac;
        const float c1 = 1.5f * t3 - 2.5f * t2 + 1.0f;
        const float c2 = -1.5f * t3 + 2.0f * t2 + 0.5f * frac;
        const float c3 = 0.5f * t3 - 0.5f * t2;
        for (int i = 0; i < n; ++i)
            dst[i] = (c0 * t[i] + c1 * t[i + 1] + c2 * t[i + 2] + c3 * t[i + 3]) * win[i];
    }
}

// ---------------------------------------------------------- read-only UI
// A pure read of existing state for the editor's spectrograph: the live
// partials of the sine bank (freq/amp — the same state
// renderSample() renders) and the smoothed noise-floor shape between them.
// No writes, no non-const calls, no engine-state allocation (only the
// returned copy allocates). Null channels (engine not prepared yet) yield
// an empty view. The audio path is structurally unaffected — run_tests
// compiles this TU but never calls it.
SpectrumView SpectralEngine::takeSpectrumView() const noexcept
{
    SpectrumView v;
    v.sampleRate = fs;
    v.fftSize = N;
    v.hop = hop;
    v.latency = latency;

    for (int c = 0; c < nCh; ++c)
    {
        const auto* ch = chan[static_cast<size_t> (c)].get();
        if (ch == nullptr)
            continue;   // not prepared yet — no state to read

        ChannelView cv;
        cv.residual = residual;

        // Live slots in render order: s in [0, loopCount), alive[s] != 0.
        cv.partials.reserve (static_cast<size_t> (ch->loopCount));
        for (int s = 0; s < ch->loopCount; ++s)
        {
            if (ch->alive[static_cast<size_t> (s)] == 0)
                continue;
            PartialInfo pi;
            pi.freq = ch->trkFreq[static_cast<size_t> (s)];
            pi.renderFreq = ch->renderFreq[static_cast<size_t> (s)];   // rendered fEff
            pi.amp = ch->bank.amp[static_cast<size_t> (s)];
            pi.slot = s;                                               // stable bank slot
            pi.birth = ch->birthGen[static_cast<size_t> (s)];          // birth generation
            pi.ghost = ch->slotGhost[static_cast<size_t> (s)];          // display metadata
            pi.dying = ch->dying[static_cast<size_t> (s)] != 0;         // display metadata
            cv.partials.push_back (pi);
        }

        // Smoothed noise-floor shape, one entry per fine band (the first
        // bandLoHz.size() of bandRms are the real bands).
        const size_t nBands = bandLoHz.size();
        cv.noiseBandHz.resize (nBands);
        cv.noiseBandRms.resize (nBands);
        for (size_t b = 0; b < nBands; ++b)
        {
            cv.noiseBandHz[static_cast<size_t> (b)] =
                std::sqrt (bandLoHz[static_cast<size_t> (b)] * bandHiHz[static_cast<size_t> (b)]);
            cv.noiseBandRms[static_cast<size_t> (b)] = ch->bandRms[static_cast<size_t> (b)];
        }

        v.channels.push_back (std::move (cv));
        ++v.numChannels;
    }

    return v;
}

// ---------------------------------------------------------- read-only UI
// Playhead / buffer extension: the analysis playhead
// position (readPos / writeCount / effSpeed), the lookback horizon
// (lagMax), and the last H samples of the input history per channel —
// the raw audio in the buffer, copied with the existing const copyRange
// (wrap-around + zero-fill already handled). Pure reads of the same
// members the audio path writes; no writes, no non-const calls, no new
// engine state (only v.historyL / v.historyR allocate).
void SpectralEngine::extendWithPlayhead (SpectrumView& v, int historyLength) const noexcept
{
    v.writeCount = writeCount;
    v.readPos = readPos;
    v.effSpeed = effSpeed;
    v.lagMax = lagMax;

    if (historyLength <= 0)
        return;

    const int H = historyLength;
    const int64_t start = writeCount - H;   // copyRange zero-fills below 0

    if (chan[0] != nullptr)
    {
        v.historyL.resize (static_cast<size_t> (H));
        copyRange (*chan[0], start, H, v.historyL.data());
    }
    if (nCh >= 2 && chan[1] != nullptr)
    {
        v.historyR.resize (static_cast<size_t> (H));
        copyRange (*chan[1], start, H, v.historyR.data());
    }

    if (! v.historyL.empty() || ! v.historyR.empty())
        v.historyLength = H;
}

// ---------------------------------------------------------- read-only UI
// Follow-window input copy: the same const copyRange read as
// extendWithPlayhead, but anchored at an arbitrary absolute input position
// instead of the newest sample. `monoOut` is the 0.5*(L+R) mix the waveform
// draws (mono engines just take channel 0). Pure read: no engine state is
// written and the audio path never calls it; positions outside the history are
// zero-filled by copyRange (already the case at the buffer edges).
void SpectralEngine::copyHistoryAt (int64_t start, int length, std::vector<float>& monoOut) const noexcept
{
    const int n = static_cast<int> (std::max (0, length));
    monoOut.assign (static_cast<size_t> (n), 0.0f);
    if (n == 0 || chan[0] == nullptr)
        return;

    std::vector<float> left (static_cast<size_t> (n));
    copyRange (*chan[0], start, n, left.data());

    if (nCh >= 2 && chan[1] != nullptr)
    {
        std::vector<float> right (static_cast<size_t> (n));
        copyRange (*chan[1], start, n, right.data());
        for (int i = 0; i < n; ++i)
            monoOut[static_cast<size_t> (i)] =
                0.5f * (left[static_cast<size_t> (i)] + right[static_cast<size_t> (i)]);
    }
    else
    {
        monoOut.swap (left);
    }
}

} // namespace ss
