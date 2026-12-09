// Partials.cpp
// ----------------------------------------------------------------------------
// SpectralStretch engine: per-hop analysis orchestration, peak picking,
// partial tracking, and the phase-locked rotor / amplitude-ramp updates.
// (Split out of the former single-header engine; behaviour unchanged.)
//
// The per-hop pipeline (steps 1..9) is one method per step:
//   1-3 pickPeaks()            Partials.cpp
//   4   refinePeaks()          Shaping.cpp (sine limiter, spectral tilt live here)
// 4c appendLowPeak LowBand.cpp (dedicated sub-cut low-band line)
// 4p leakageCorrect Leakage.cpp (pass 1b, joint leakage-corrected re-estimation)
//   5   applySpectralGate()    Shaping.cpp (spectral gate target + energy compensation)
//   6   envelopeLock()         Shaping.cpp (short-window energy lock)
// 6p  applyPitchGrid()        Partials.cpp (measured-source snap; runs before 6a/6b)
// 6a  appendBlurGhosts       Blur.cpp (blur-diffusion ghost cloud, stereo-mastered)
// 6b  appendClonePeaks Partials.cpp (clone ghost peaks, slot-budgeted)
//   7   trackPartials()        Partials.cpp
// 7b coupleStereoFrequencies Partials.cpp (common L/R frequency per matched pair)
//   8   updateRotors()         Partials.cpp (phase lock, amplitude targets; release state)
// 8b lockStereoImage Partials.cpp (measured L/R relative phase per pair)
//   9   updateNoise()          Analysis.cpp
// out release applyReleaseStage EngineCore.cpp (per output hop, after the frame hold,
//                                before the bank renders; release > 0 only)
//
// The pipeline runs in two passes over the channels so both channels' steps 1-9
// complete before either channel's step 8: the peak list of each channel is staged in the
// Channel between the passes, and step 7b couples matched L/R partial frequencies while step
// 8b restores their measured relative phase. At speed 1 both are skipped and the two-pass
// split is bit-identical to the old one.
// ----------------------------------------------------------------------------

#include "SpectralEngine.h"

#include <cmath>
#include <cstdio>
#include <limits>

#if defined(_MSC_VER)
 #include <intrin.h>   // _BitScanForward for the portable countTrailingZeros
#endif

namespace ss
{

namespace
{
    // Index of the lowest set bit of a non-zero 32-bit mask. The AVX2 peak scan
    // walks its 8-bin candidate mask from the bottom up so the candidate list stays in
    // ascending bin order; __builtin_ctz does not exist on MSVC. _BitScanForward returns
    // the identical index, and the scalar fallback is a plain shift loop. Callers only pass
    // non-zero masks (while (mask != 0u)), so the undefined input never occurs.
    inline int countTrailingZeros (unsigned mask) noexcept
    {
#if defined(_MSC_VER)
        unsigned long index = 0;
        _BitScanForward (&index, mask);
        return static_cast<int> (index);
#elif defined(__GNUC__) || defined(__clang__)
        return __builtin_ctz (mask);
#else
        int n = 0;
        while ((mask & 1u) == 0u) { mask >>= 1; ++n; }
        return n;
#endif
    }

    // Per-rank Pluck shape (1 = the plain release). `rank` is the partial's index in the
    // ascending measured peak list. Shared by the tracked amplitude decay (step 8) and the
    // dying tail (step 7/8), so a partial's death follows the same per-harmonic curve it
    // was already decaying with. pluckAmount == 0 returns exactly 1 without evaluating the
    // curve, which keeps the no-pluck path bit-identical.
    inline float pluckRankShape (const Params& p, int rank)
    {
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wfloat-equal"
#endif
        const bool on = (p.pluckAmount != 0.0f);   // host-supplied APVTS "feature off" value
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
        if (! on)
            return 1.0f;
        const float amount = std::clamp (p.pluckAmount, 0.0f, 1.0f);
        if (p.pluckCurve == 1)
            return 1.0f + SpectralEngine::kPluckBloomGain * amount
                          * std::min (static_cast<float> (rank), SpectralEngine::kPluckBloomRankSpan)
                          / SpectralEngine::kPluckBloomRankSpan;
        return 1.0f / (1.0f + amount * static_cast<float> (rank));
    }
} // namespace

// --------------------------------------------------- analysis + tracking
// Steps 1-7 for one channel. When `stage` is set, the resulting peak list is also staged in
// `ch` so it survives the other channel's analysis (the pk* arrays are shared scratch); the
// rotor update (step 8) and step 9 then run later, from the staging (see stereoFixApplies()).
// At the default speed `stage` is false and this is the original single-pass step 1-7 code.
void SpectralEngine::analyseFrame (Channel& ch, double center, const Params& p, bool stage)
{
    loadFrameN (ch, center, N, window.data(), frame.data(), p.interpolation);
    fft.forward (frame.data(), re.data(), im.data());

    const float* R = re.data();
    const float* I = im.data();
    float* P = m2.data();
    for (int k = 0; k <= M; ++k)
        P[k] = R[k] * R[k] + I[k] * I[k];

    int np = pickPeaks();
    ch.lastCandidatePeaks = lastPickCount;   // candidates before the bank cap (diagnostic)
    float ePart = 0.0f;
    refinePeaks (P, R, I, np, p, ePart);
    // carry a strong sub-cut line into the model (no-op unless the dedicated
    // long-window path is active and a stable line was found). Runs after step 4's shaping
    // so its measured amplitude is not re-estimated from a bin the main FFT cannot resolve.
    // The measurement runs at every speed; the close-pair resolver also runs on the two-pass
    // path (its master/follower split keeps the L/R pairs coherent). The same long-window
    // measurement can supply the STABLE frequency of a near-cut main-scan line when the
    // phase lock is released; that line keeps the main scan's presence/amplitude/phase and
    // nothing is injected for it.
    const bool nonUnitSpeed = std::fabs (std::fabs (effSpeed) - 1.0) > 1.0e-9;
    // Diagnostic variant: skip the dedicated low-band line and the close-pair split on the
    // non-unit-speed path (the sub-cut tracker and near-cut frequency stabilisation live here).
    if (! (diagNoLowBand && nonUnitSpeed))
        np = appendLowPeak (ch, np, ePart, center, p, ! closePairTestOff, nonUnitSpeed);
    else
    {
        ch.nPairs = 0;
        ch.nCand = 0;
        nSharedPairs = 0;
    }
    // the residual layer's model uses the measured, unshaped and pre-gate
    // amplitudes; copy them before the spectral gate reduces the shaped ones. residual == 0
    // is the default and skips the copy entirely (the layer's exact-no-op path).
    if (residual > 0.0f)
        for (int j = 0; j < np; ++j) pkAmpMeas[static_cast<size_t> (j)] = pkAmpRaw[static_cast<size_t> (j)];
    applySpectralGate (ch, P, np, ePart, p);
    envelopeLock (ch, center, np, p);
    // step 6p: the pitch grid snaps the MEASURED peaks. Deliberately after step 6 (the
    // envelope lock keeps referencing the measured amplitudes) and before the blur/clone
    // spawners and tracking, so the ghosts are built from the snapped sources and Pitch /
    // Refractor / clone shift / the cloud then move off that grid instead of being re-gridded.
    applyPitchGrid (np, p);
    // step 6a: the blur-diffusion cloud, then step 6b: the clone ghosts.
    // Deliberately AFTER step 6 so the envelope lock (and the originals' amplitude targets,
    // which come from it) see only the measured partials. Blur runs first because its cloud
    // must stay inside the bank and clones take what is left; both are exact no-ops at their
    // default amounts. Channel 0 is the master for the blur cloud (the other channel adopts
    // its ghost frequencies/phases), which keeps the diffusion stereo-coherent.
    const bool blurMaster = (nCh < 2) || (&ch == chan[0].get());
    np = appendBlurGhosts (np, p, blurMaster);
    np = appendClonePeaks (np, p);
    trackPartials (ch, np, p);
    ch.npPeaks = np;
    if (stage)
        stagePeaks (ch, np);
}

// Keep the step-1..7 peak list of `ch` in the channel (staged), so the other
// channel's analysis cannot overwrite it.
void SpectralEngine::stagePeaks (Channel& ch, int np)
{
    ch.npPeaks = np;
    // step 6's per-half-octave envelope-lock gains are shared scratch; keep this channel's.
    for (int b = 0; b <= nEnv; ++b)
        ch.stEnvGain[static_cast<size_t> (b)] = envGain[static_cast<size_t> (b)];
    for (int j = 0; j < np; ++j)
    {
        const size_t sj = static_cast<size_t> (j);
        ch.stFreq[sj] = pkFreq[sj];
        ch.stAmp[sj]  = pkAmp[sj];
        ch.stCr[sj]   = pkCr[sj];
        ch.stCi[sj]   = pkCi[sj];
        ch.stGate[sj] = pkGateTarget[sj];
        ch.stBand[sj] = pkBand[sj];
        ch.stSlot[sj] = pkSlot[sj];
        ch.stBorn[sj] = pkBorn[sj];
        ch.stGhost[sj] = pkGhost[sj];
        ch.stGhostKey[sj] = pkGhostKey[sj];
        ch.stLow[sj] = pkLow[sj];
        ch.stGrid[sj] = pkGridSemis[sj];
    }
}

// Copy a staged peak list back into the shared scratch for updateRotors (step 8,
// which is otherwise unchanged). A pure float/int copy, so at speed 1 the render is
// bit-identical to the single-pass pipeline.
void SpectralEngine::restorePeaks (Channel& ch)
{
    const int np = ch.npPeaks;
    for (int b = 0; b <= nEnv; ++b)
        envGain[static_cast<size_t> (b)] = ch.stEnvGain[static_cast<size_t> (b)];
    for (int j = 0; j < np; ++j)
    {
        const size_t sj = static_cast<size_t> (j);
        pkFreq[sj] = ch.stFreq[sj];
        pkAmp[sj]  = ch.stAmp[sj];
        pkCr[sj]   = ch.stCr[sj];
        pkCi[sj]   = ch.stCi[sj];
        pkGateTarget[sj] = ch.stGate[sj];
        pkBand[sj] = ch.stBand[sj];
        pkSlot[sj] = ch.stSlot[sj];
        pkBorn[sj] = ch.stBorn[sj];
        pkGhost[sj] = ch.stGhost[sj];
        pkGhostKey[sj] = ch.stGhostKey[sj];
        pkLow[sj] = ch.stLow[sj];
        pkGridSemis[sj] = ch.stGrid[sj];
    }
}

// Steps 1-3: local maxima above the built-in gate (~-90 dBFS), sidelobe rejection, keep the
// strongest `bankSize`.
// Sub-threshold peaks are NOT dropped any more: the old user floor gate removed
// quiet peaks from the bank (so they vanished rather than faded). The built-in ~-90 dBFS gate
// stays as the noise floor limit; everything above it is tracked and shaped by the spectral
// gate in step 5/8.
int SpectralEngine::pickPeaks()
{
    const float* P = m2.data();

    // Nothing is folded until this hop's step 3 drops a peak.
    foldActive = false;

    // ---- 1. local maxima above the gate
    // The scan is 8 bins wide with AVX2. The comparisons are the same IEEE
    // compares as the scalar loop (strictly greater on the left neighbour, greater-or-equal on
    // the right - this is what makes the plateau centre, not both ends, a peak), so the
    // candidate set and its ascending order are BIT-IDENTICAL; only the scanning is vectorised.
    // The sqrt and the store stay scalar.
    int nc = 0;
    int k = kLo;
#if defined(__AVX2__)
    const __m256 gateV = _mm256_set1_ps (gateM2);
    for (; k + 7 <= kHi; k += 8)
    {
        const __m256 left  = _mm256_loadu_ps (P + k - 1);
        const __m256 mid   = _mm256_loadu_ps (P + k);
        const __m256 right = _mm256_loadu_ps (P + k + 1);
        const __m256 gtL = _mm256_cmp_ps (mid, left,  _CMP_GT_OQ);
        const __m256 geR = _mm256_cmp_ps (mid, right, _CMP_GE_OQ);
        const __m256 gtG = _mm256_cmp_ps (mid, gateV, _CMP_GT_OQ);
        const __m256 ok = _mm256_and_ps (_mm256_and_ps (gtL, geR), gtG);
        unsigned slotMask = static_cast<unsigned> (_mm256_movemask_ps (ok));
        while (slotMask != 0u)
        {
            const int b = countTrailingZeros (slotMask);
            const int kk = k + b;
            candBin[static_cast<size_t> (nc)] = kk;
            candMag[static_cast<size_t> (nc)] = std::sqrt (P[kk]);
            ++nc;
            slotMask &= slotMask - 1u;
        }
    }
#endif
    for (; k <= kHi; ++k)
    {
        const float v = P[k];
        if (v > P[k - 1] && v >= P[k + 1] && v > gateM2)
        {
            candBin[static_cast<size_t> (nc)] = k;
            candMag[static_cast<size_t> (nc)] = std::sqrt (v);
            ++nc;
        }
    }

    // ---- 2. reject window sidelobes of much stronger neighbours
    int np = 0;
    for (int j = 0; j < nc; ++j)
    {
        const int bj = candBin[static_cast<size_t> (j)];
        const float mj = candMag[static_cast<size_t> (j)];
        bool reject = false;

        for (int q = j - 1; q >= 0 && !reject; --q)
        {
            const int d = bj - candBin[static_cast<size_t> (q)];
            if (d > 8) break;
            const float mq = candMag[static_cast<size_t> (q)];
            if ((d <= 4 && mq > 20.0f * mj) || mq > 100.0f * mj) reject = true;
        }
        for (int q = j + 1; q < nc && !reject; ++q)
        {
            const int d = candBin[static_cast<size_t> (q)] - bj;
            if (d > 8) break;
            const float mq = candMag[static_cast<size_t> (q)];
            if ((d <= 4 && mq > 20.0f * mj) || mq > 100.0f * mj) reject = true;
        }

        if (!reject)
        {
            pkBin[static_cast<size_t> (np)] = bj;
            pkMag[static_cast<size_t> (np)] = mj;
            pkScore[static_cast<size_t> (np)] = mj * selTilt[static_cast<size_t> (bj)];
            ++np;
        }
    }

    // ---- 3. keep `bankSize` (stays sorted by frequency)
    lastPickCount = np;   // diagnostic: candidates before the bank cap
    if (np > bankSize)
        np = selectBankPeaks (np);

    // A fresh peak list means every kept peak is a MEASURED partial: clear the ghost
    // markers left by the previous hop here, before appendLowPeak/appendClosePairs read them.
    // The ghost spawners (step 6a/6b) rewrite the markers for the peaks they emit.
    for (int j = 0; j < np; ++j) { pkGhost[static_cast<size_t> (j)] = 0;
                                   pkGhostKey[static_cast<size_t> (j)] = -1; }

    return np;
}

// Step 3: the bank cap is a SPECTRAL DISTRIBUTION, not a global ranking.
//
// A large FFT resolves far more local maxima than the bank has slots: at 48 kHz / N = 16384
// the amen break finds ~1800 peaks per hop for 512 slots, and the global `magnitude *
// selTilt` ranking keeps the low/mid bands and empties the top (selTilt's 3x boost is only
// ~9.5 dB, far less than the 1/f programme tilt). The wet then reads as spectrally cut.
//
// So the peaks are split into OCTAVE bands (quotaBandOf, built on the same contiguous bin
// ranges the detector scans):
//   * every non-empty band first keeps an EQUAL share of the bank (bankSize / nBands), so a
//     sparse bass octave is not outvoted by a dense cymbal octave;
//   * the remainder goes, one slot at a time, to the band with the largest RELATIVE deficit
//     (found - kept) / (kept + 1), so the dense top bands (which hold most of the extra
//     resolution) get the extra slots;
//   * within a band the strongest peaks by the existing score (magnitude * selTilt) are kept.
//
// The peaks that do not fit are NOT a hidden layer. Their measured power (0.5 A^2,
// measured exactly like a kept peak with refineMeasuredPeak) is summed per band into
// foldDrop[], and applyBankFold - after this hop's step-4 measurement - scales that band's
// kept amplitudes by sqrt(1 + P_drop/P_keep). The band's spectral SHAPE is the kept peaks'
// shape (a uniform band gain), the band's POWER is exact, and the energy lives in the sines
// the bank actually emits: a lowered bank is a genuinely smaller model, not a reconstruction.
// The total model energy is unchanged by the fold, so the step-5 comp needs no extra term.
// A band with no kept peak simply loses its energy (a real bank limit: no cross-band
// invention). A hop that fits the bank never reaches here: the default material (Auto 2048)
// is bit-identical, and residual 0 with nothing dropped stays an exact no-op.
int SpectralEngine::selectBankPeaks (int np)
{
    const int nB = std::min (nQuotaBands, kQuotaBands);
    for (int b = 0; b < nB; ++b) { quotaQuota[static_cast<size_t> (b)] = 0;
                                   foldDrop[static_cast<size_t> (b)] = 0.0f; }
    foldActive = false;

    // ---- band ranges: the peak list is ascending in bin, so each band is a contiguous run
    int bandFirst[kQuotaBands], bandN[kQuotaBands];
    for (int b = 0; b < nB; ++b) { bandFirst[b] = -1; bandN[b] = 0; }
    for (int j = 0; j < np; ++j)
    {
        const int b = std::min (static_cast<int> (quotaBandOf[static_cast<size_t> (pkBin[static_cast<size_t> (j)])]), nB - 1);
        if (bandFirst[b] < 0) bandFirst[b] = j;
        ++bandN[b];
    }
    int active = 0;
    for (int b = 0; b < nB; ++b) if (bandN[b] > 0) ++active;
    if (active == 0) return np;   // cannot happen (np > bankSize >= 2), defensive

    // ---- quota: equal share per non-empty band, then the remainder by relative deficit
    // The equal share is exact (bankSize / nBands) and `share == 0` for a very small bank, so
    // pass 1 can never exceed the bank (some bands stay empty there; the deficit loop below
    // then hands out the few slots to the most crowded bands). The loop stops at bankSize, so
    // np <= bankSize holds for any user bank.
    const int share = bankSize / active;
    int assigned = 0;
    for (int b = 0; b < nB; ++b)
    {
        if (bandN[b] == 0) continue;
        quotaQuota[static_cast<size_t> (b)] = std::min (bandN[b], share);
        assigned += quotaQuota[static_cast<size_t> (b)];
    }
    while (assigned < bankSize)
    {
        int best = -1;
        float bestDef = 0.0f;
        for (int b = 0; b < nB; ++b)
        {
            const int q = quotaQuota[static_cast<size_t> (b)];
            if (q >= bandN[b]) continue;
            const float def = static_cast<float> (bandN[b] - q) / static_cast<float> (q + 1);
            if (def > bestDef) { bestDef = def; best = b; }
        }
        if (best < 0) break;   // every peak already fits (np <= bankSize)
        ++quotaQuota[static_cast<size_t> (best)];
        ++assigned;
    }

    // ---- per band: keep the strongest `quota` by score, mark the rest as dropped
    for (int b = 0; b < nB; ++b)
    {
        const int lo = bandFirst[b];
        const int nb = bandN[b];
        if (lo < 0 || nb == 0) continue;
        const int keep = std::min (quotaQuota[static_cast<size_t> (b)], nb);
        float thr = -1.0f;
        if (keep < nb && keep > 0)
        {
            // scoreTmp is free here (detection finished); copy the band's scores and find the
            // keep-th strongest. Ties are capped by `taken` below, so exactly `keep` survive.
            std::copy (pkScore.begin() + lo, pkScore.begin() + lo + nb, scoreTmp.begin());
            std::nth_element (scoreTmp.begin(), scoreTmp.begin() + (keep - 1), scoreTmp.begin() + nb,
                              std::greater<float>());
            thr = scoreTmp[static_cast<size_t> (keep - 1)];
        }
        int taken = 0;
        for (int j = lo; j < lo + nb; ++j)
        {
            const bool keepIt = (keep >= nb) || (taken < keep && pkScore[static_cast<size_t> (j)] >= thr);
            pkKeep[static_cast<size_t> (j)] = keepIt ? 1 : 0;
            if (keepIt) ++taken;
        }
    }

    // ---- compact the kept peaks in frequency order; sum the dropped power per band
    int w = 0;
    for (int j = 0; j < np; ++j)
    {
        const size_t sj = static_cast<size_t> (j);
        if (pkKeep[sj])
        {
            const size_t d = static_cast<size_t> (w++);
            pkBin[d] = pkBin[sj];
            pkMag[d] = pkMag[sj];
            pkScore[d] = pkScore[sj];
            continue;
        }

        // The dropped peak's MEASURED power (same estimator as a kept peak) joins its band's
        // fold, so the kept peaks of that band carry it after applyBankFold.
        const int b = std::min (static_cast<int> (quotaBandOf[static_cast<size_t> (pkBin[sj])]), nB - 1);
        float freq, amp, cr, ci;
        refineMeasuredPeak (m2.data(), re.data(), im.data(), pkBin[sj], pkMag[sj], freq, amp, cr, ci);
        foldDrop[static_cast<size_t> (b)] += 0.5f * amp * amp;
        foldActive = true;
    }
    return w;
}

// Step 4b: fold the power the bank cap had to drop into the peaks it kept.
//
// Every step before this measured the kept peaks exactly like the input (pass 1 + the joint
// leakage correction); the per-octave selection in step 3 already put the dropped power into
// foldDrop[]. For each band,
//     g = sqrt(1 + P_drop/P_keep)         (P = sum of the measured 0.5 A^2)
// and every kept peak of that band is scaled by g. The amplitude scaling preserves the band's
// spectral shape (one gain for the whole band), makes the band's power exact, and keeps the
// total model energy unchanged, so ePart, the step-5 comp, the envelope lock, the gate,
// formant, clones and blur all see ordinary measured partials - no separate energy term and
// no hidden layer. A band with nothing kept simply loses its dropped energy (a real bank
// limit; no cross-band invention).
//
// P_drop is each dropped peak's PASS-1 estimate (step 3 measures the dropped peaks while the
// kept set has not been re-estimated yet); on the frames where the cap binds at the large
// FFT sizes the joint leakage correction is skipped anyway (> kLeakageMaxActive active peaks),
// so the two estimators agree there. A band whose kept power is effectively zero (all of its
// kept lines were corrected into silence) is left alone rather than given an unbounded gain:
// it behaves like a band with no kept peak.
//
// foldActive is false on every hop that fits the bank (the default Auto 2048 render), where
// this returns immediately and the pipeline is bit-identical.
void SpectralEngine::applyBankFold (int np)
{
    if (!foldActive) return;
    foldActive = false;   // consumed: every later step uses the folded amplitudes

    const int nB = std::min (nQuotaBands, kQuotaBands);
    for (int b = 0; b < nB; ++b) foldKeep[static_cast<size_t> (b)] = 0.0f;

    for (int j = 0; j < np; ++j)
    {
        const size_t sj = static_cast<size_t> (j);
        const int b = std::min (static_cast<int> (quotaBandOf[static_cast<size_t> (pkBin[sj])]), nB - 1);
        const float a = pkAmpRaw[sj];
        foldKeep[static_cast<size_t> (b)] += 0.5f * a * a;
    }

    // foldKeep now holds the per-band gain (one sqrt per band, not per peak).
    for (int b = 0; b < nB; ++b)
    {
        const float drop = foldDrop[static_cast<size_t> (b)];
        const float keep = foldKeep[static_cast<size_t> (b)];
        foldKeep[static_cast<size_t> (b)] = (drop > 0.0f && keep > 1.0e-20f)
            ? std::sqrt (1.0f + drop / keep) : 1.0f;
    }

    for (int j = 0; j < np; ++j)
    {
        const size_t sj = static_cast<size_t> (j);
        const int b = std::min (static_cast<int> (quotaBandOf[static_cast<size_t> (pkBin[sj])]), nB - 1);
        pkAmpRaw[sj] *= foldKeep[static_cast<size_t> (b)];
    }
}

// append one ghost at f_j * 2^(cloneShift/12), amplitude pkAmp[j] * cloneAmount, inheriting
// the source's measured phase and coarse envelope band. The ghosts are merged into the peak
// list in ascending frequency, so steps 7/8 treat them exactly like measured partials for
// births, amplitude ramps, release, slots and (via pkGhost) phase-lock handling — no parallel
// amplitude pipeline. cloneAmount == 0 returns immediately: no ghost is ever spawned.
//
// Slot budget (documented in architecture.md §3/§4): live input partials always have
// priority. Ghosts may use only the slots the originals leave free, so
//     ghosts <= bankSize - np
// (and never past the peak scratch capacity). When that budget is smaller than the number of
// candidates, the QUIETEST sources lose their ghost first (nth_element on pkAmp); no original
// is ever dropped or starved. Candidates whose shifted frequency falls outside the synthesised
// band [20 Hz, 0.49 fs] are skipped (the rotor would otherwise clamp/alias at Nyquist).
int SpectralEngine::appendClonePeaks (int np, const Params& p)
{
    if (!(p.cloneAmount > 0.0f))
        return np;   // cloneAmount is a host-supplied "0 = off" value: exact no-op path

    const int room = std::min (bankSize, static_cast<int> (mergePeaks.size())) - np;
    if (room <= 0) return np;   // originals already fill the budget: no ghost slots left

    const float amount = std::clamp (p.cloneAmount, 0.0f, 1.0f);
    const float ratio  = std::exp2 (p.cloneShift * (1.0f / 12.0f));   // one exp2 per hop
    const float fMin = static_cast<float> (kLo) * binHz;
    const float fMax = static_cast<float> (kHi) * binHz;

    // ---- candidate sources (valid shifted frequency, audible)
    // When the blur cloud is on, only the measured peaks may be cloned: the cloud is
    // already a synthesised copy, and copying it again would square the ghost count.
    const bool blurOn = p.blurAmount > 0.0f;
    int ncand = 0;
    for (int j = 0; j < np; ++j)
    {
        if (blurOn && pkGhost[static_cast<size_t> (j)] != 0) continue;
        const float f = pkFreq[static_cast<size_t> (j)] * ratio;
        if (f >= fMin && f <= fMax && pkAmp[static_cast<size_t> (j)] > 0.0f)
            cloneSrc[static_cast<size_t> (ncand++)] = j;
    }
    if (ncand == 0) return np;

    // ---- slot budget: keep the loudest `ng` candidates, drop the quietest ghosts
    int ng = std::min (room, ncand);
    if (ng < ncand)
    {
        for (int i = 0; i < ncand; ++i)
            scoreTmp[static_cast<size_t> (i)] = pkAmp[static_cast<size_t> (cloneSrc[static_cast<size_t> (i)])];
        std::nth_element (scoreTmp.begin(), scoreTmp.begin() + (ng - 1), scoreTmp.begin() + ncand,
                          std::greater<float>());
        const float thr = scoreTmp[static_cast<size_t> (ng - 1)];
        int keep = 0;
        for (int i = 0; i < ncand; ++i)
        {
            const int j = cloneSrc[static_cast<size_t> (i)];
            if (pkAmp[static_cast<size_t> (j)] >= thr && keep < ng)
                cloneSrc[static_cast<size_t> (keep++)] = j;
        }
        ncand = keep;
    }

    // ---- merge originals and ghosts (both ascending in frequency) into one peak list
    int a = 0, b = 0, w = 0;
    auto emitOriginal = [&] (int j) {
        const size_t si = static_cast<size_t> (j), di = static_cast<size_t> (w++);
        // With the blur cloud active, carry its ghost marker through this merge;
        // with blur off every current peak is measured (any flag is stale from an older hop).
        const uint8_t origGhost = blurOn ? pkGhost[si] : static_cast<uint8_t> (0);
        mergePeaks[di] = MergePeak { pkFreq[si], pkAmp[si], pkCr[si], pkCi[si],
                                     pkAmpMeas[si], pkGateTarget[si], pkBin[si], pkBand[si], origGhost,
                                     pkLow[si], 1.0f, 0.0f, 0, pkGridSemis[si] };
    };
    auto emitGhost = [&] (int j) {
        const size_t si = static_cast<size_t> (j), di = static_cast<size_t> (w++);
        const float f = pkFreq[si] * ratio;
        const int bin = std::clamp (static_cast<int> (std::lround (f / binHz)), 0, M);
        // Ghost inherits the SOURCE's band: the clone follows its original's short-time
        // envelope (its own shifted band has no measured source energy of its own).
        // It also inherits the source's spectral-gate target, so a gated partial's
        // clone is gated with it instead of staying at full level.
        mergePeaks[di] = MergePeak { f, pkAmp[si] * amount, pkCr[si], pkCi[si],
                                     0.0f, pkGateTarget[si], bin, pkBand[si], 1, 0 };
    };
    while (a < np && b < ncand)
    {
        const float gf = pkFreq[static_cast<size_t> (cloneSrc[static_cast<size_t> (b)])] * ratio;
        if (pkFreq[static_cast<size_t> (a)] <= gf) emitOriginal (a++);
        else                                      emitGhost (b++);
    }
    while (a < np)   emitOriginal (a++);
    while (b < ncand) emitGhost (b++);

    for (int i = 0; i < w; ++i)
    {
        const MergePeak& m = mergePeaks[static_cast<size_t> (i)];
        const size_t si = static_cast<size_t> (i);
        pkFreq[si] = m.freq;
        pkAmp[si]  = m.amp;
        pkCr[si]   = m.cr;
        pkCi[si]   = m.ci;
        pkBin[si]  = m.bin;
        pkBand[si] = m.band;
        pkGhost[si] = m.ghost;
        pkGhostKey[si] = m.ghostKey;
        pkLow[si] = m.low;
        pkAmpMeas[si] = m.ampMeas;
        pkGateTarget[si] = m.gate;
        pkGhostQr[si] = m.gqr;
        pkGhostQi[si] = m.gqi;
        pkGhostQOk[si] = m.gqOk;
        pkGridSemis[si] = m.gridSemis;
    }
    return w;
}

// Step 6p: the pitch grid. Snap every measured peak onto the exponential grid anchored at
// A4 and store the signed snap offset (semitones from the measured frequency). The offsets
// later release the phase lock by exactly the distance the snap moved the partial; the
// snapped frequency is what the rest of the pipeline sees, so the blur/clone spawners build
// their ghosts from it and Pitch/Refractor/clone shift add on top of it.
//
// This is deliberately a measurement-side step: it runs before the ghost spawners and the
// tracker, never on the final transformed/rendered frequency. pitchQuant == 0 skips the loop
// entirely, so the default render and the golden are bit-identical.
void SpectralEngine::applyPitchGrid (int np, const Params& p)
{
    // Host-supplied "off" value: exact no-op, no peak scratch is touched.
    if (! (p.pitchQuant > 0.0f))
        return;

    const float d = static_cast<float> (pitchQuantDivisions (p.pitchQuant));
    for (int j = 0; j < np; ++j)
    {
        const size_t sj = static_cast<size_t> (j);
        const float f = pkFreq[sj];
        if (! (f > 0.0f))
        {
            pkGridSemis[sj] = 0.0f;
            continue;
        }
        const float oct = std::log2 (f * (1.0f / 440.0f));
        const float snapped = std::round (oct * d) / d;
        pkFreq[sj] = 440.0f * std::exp2 (snapped);
        pkGridSemis[sj] = 12.0f * (snapped - oct);
    }
}

// Step 7: partial tracking (match peaks to tracked slots, births, order, dying slots).
void SpectralEngine::trackPartials (Channel& ch, int np, const Params& p)
{
    auto& bank = ch.bank;
    float* amp = bank.amp.data();
    float* step = bank.step.data();
    uint8_t* alive = ch.alive.data();
    uint8_t* matched = ch.matched.data();
    uint8_t* dying = ch.dying.data();
    float* dyingTauHops = ch.dyingTauHops.data();
    float* dyingAmp0 = ch.dyingAmp0.data();
    float* dyingElapsed = ch.dyingElapsed.data();

    // pkGhost is only rewritten by appendBlurGhosts/appendClonePeaks when one of
    // them is on; with both off every peak is a measured partial (the guard also keeps the
    // default path independent of any stale flags from an earlier ghost hop).
    const bool cloneOn = p.cloneAmount > 0.0f;
    const bool blurOn  = p.blurAmount > 0.0f;
    const bool anyGhost = cloneOn || blurOn;
    auto isGhost = [&] (int j) { return anyGhost && pkGhost[static_cast<size_t> (j)] != 0; };
    // Dying state: when release > 0 a tracked slot that loses its measured peak is held and
    // faded instead of dying in one hop. release == 0 keeps the original one-hop fade path.
    const bool releaseOn = p.release > 0.0f;

    // slots beyond the (possibly reduced) bank size die
    int oc = 0;
    for (int i = 0; i < ch.orderCount; ++i)
    {
        const int s = ch.order[static_cast<size_t> (i)];
        if (s >= bankSize) { alive[s] = 0; ch.slotGhost[static_cast<size_t> (s)] = 0;
                             ch.relActive[static_cast<size_t> (s)] = 0; }
        else ch.order[static_cast<size_t> (oc++)] = s;
    }
    ch.orderCount = oc;
    for (int i = 0; i < oc; ++i) matched[ch.order[static_cast<size_t> (i)]] = 0;

    // A clone that lands exactly on an existing harmonic puts two peaks at
    // (nearly) the same frequency; their order can flip between hops. The pitch grid also
    // produces duplicates: several measured peaks can snap onto the same grid point at high
    // dials. Keep the original matcher untouched at the default (bit-identical no-op path) and
    // use the duplicate-tolerant walk while a ghost feature or the grid is on.
    const bool cloneMatch = anyGhost || p.pitchQuant > 0.0f;

    int tp = 0;
    for (int j = 0; j < np; ++j)
    {
        const float f = pkFreq[static_cast<size_t> (j)];
        // The dedicated sub-cut line is matched with a tight tolerance in Hz: the
        // main tracker's 1.5-bin rule is 35 Hz at Auto, which would let a 10 Hz line steal a
        // 30 Hz partial's slot. Low peaks are only injected by the long-window tracker and are
        // stable to << 0.1 Hz, so 10 % (min 0.5 Hz) is ample.
        const float tol = pkLow[static_cast<size_t> (j)]
            ? std::max (0.5f, 0.1f * f)
            : std::max (1.5f * binHz, 0.01f * f);

        while (tp < oc)
        {
            const int s = ch.order[static_cast<size_t> (tp)];
            if ((!cloneMatch || !matched[s]) && ch.trkFreq[static_cast<size_t> (s)] >= f - tol)
                break;
            ++tp;
        }

        int best = -1;
        float bestD = tol + 1.0f;
        for (int c = tp; c < oc && c < tp + 2; ++c)
        {
            const int s = ch.order[static_cast<size_t> (c)];
            if (matched[s]) continue;
            const float d = std::fabs (ch.trkFreq[static_cast<size_t> (s)] - f);
            if (d <= tol && d < bestD) { bestD = d; best = c; }
        }

        if (best >= 0)
        {
            const int s = ch.order[static_cast<size_t> (best)];
            matched[s] = 1;
            pkSlot[static_cast<size_t> (j)] = s;
            pkBorn[static_cast<size_t> (j)] = 0;
            // with cloning on, do NOT skip past `best`: the other near-duplicate
            // peak must be able to reuse the still-unmatched slot at `best`; skipping it
            // made that peak re-birth every hop (slot churn -> source-phase sidebands that
            // could cancel an un-cloned odd harmonic, e.g. -8 dB at the saw's 330 Hz).
            if (!cloneMatch) tp = best + 1;
        }
        else
        {
            pkSlot[static_cast<size_t> (j)] = -1;
        }
    }

    for (int i = 0; i < oc; ++i)
    {
        const int s = ch.order[static_cast<size_t> (i)];
        if (matched[s]) continue;
        ch.slotGhost[static_cast<size_t> (s)] = 0;
        if (! releaseOn)
        {
            alive[s] = 0;   // the original one-hop linear fade (bit-identical default)
            continue;
        }
        // Start the dying tail from the amplitude the bank is rendering now, at the last
        // rank's Pluck shape. A later measured peak can never take this slot back: the
        // frequency-sorted order only contains this hop's matched/born slots, and the birth
        // pass skips every alive slot (a dying slot included).
        dying[s] = 1;
        dyingElapsed[s] = 0.0f;
        ch.relActive[static_cast<size_t> (s)] = 0;   // the dying stage owns the fade now
        dyingAmp0[s] = std::max (std::fabs (amp[s]), ch.slotRefAmp[static_cast<size_t> (s)]);
        // Freeze the rotor at the partial's last RELIABLE rendered frequency. Both the last
        // tracked hop's phase-lock correction and the frequency estimate of a peak fading
        // through the window's edge can bias the last hop (measured: 440 -> 402 Hz), and
        // without a later measurement to correct it the dying partial would otherwise
        // free-run at the wrong pitch. Keeping the stable renderFreq and the current rotor
        // phase makes the tail a pure tone at the frequency the tap and display report.
        const float rf = ch.slotRefFreq[static_cast<size_t> (s)] > 0.0f
                       ? ch.slotRefFreq[static_cast<size_t> (s)]
                       : ch.renderFreq[static_cast<size_t> (s)];
        if (rf > 0.0f)
        {
            ch.renderFreq[static_cast<size_t> (s)] = rf;   // the tap/display keep the real pitch
            // Freeze the frame-hold endpoints too: between ticks only Interpolation reads them,
            // and a dying slot must not ramp between stale live targets. applyHeldPitch skips
            // dying slots; these keep every other path on the same constant value.
            ch.frameFreq[static_cast<size_t> (s)] = rf;
            ch.frameFreqPrev[static_cast<size_t> (s)] = rf;
            const float invFsD = static_cast<float> (1.0 / fs);
            const float rfC = std::clamp (rf * invFsD, 5.0f * invFsD, 0.49f);
            float sn, cs;
            fastSinCos (kTwoPi * rfC, sn, cs);
            bank.rr[static_cast<size_t> (s)] = cs;
            bank.ri[static_cast<size_t> (s)] = sn;
        }
        const float tauSec = releaseSeconds (p.release)
                             * pluckRankShape (p, ch.slotRank[static_cast<size_t> (s)]);
        dyingTauHops[s] = std::max (tauSec * static_cast<float> (fs)
                                    / static_cast<float> (hop), 1.0e-3f);
    }

    // births take free (silent) slots. Measured partials birth FIRST, then the
    // clone ghosts, so live input partials always have priority for the remaining free slots;
    // at cloneAmount 0 this is exactly the old single pass (every peak is an original).
    int fsl = 0;
    auto birthPass = [&] (bool ghost)
    {
        for (int j = 0; j < np; ++j)
        {
            if (pkSlot[static_cast<size_t> (j)] >= 0) continue;
            if (isGhost (j) != ghost) continue;

            int slot = -1;
            while (fsl < bankSize && (alive[fsl] || std::fabs (amp[fsl]) >= 1.0e-4f)) ++fsl;
            if (fsl < bankSize)
                slot = fsl++;
            else if (! ghost)
            {
                // Measured peaks keep priority over a full bank: reclaim the quietest dying
                // slot (its tail is truncated) so a long release cannot starve the model on
                // dense material. Ghosts never reclaim a dying measured partial.
                float quietest = std::numeric_limits<float>::max();
                for (int q = 0; q < bankSize; ++q)
                {
                    if (alive[q] && dying[q] && std::fabs (amp[q]) < quietest)
                    {
                        quietest = std::fabs (amp[q]);
                        slot = q;
                    }
                }
                if (slot >= 0)
                {
                    dying[slot] = 0;
                    ++dyingReclaims;
                }
            }
            if (slot < 0) { pkSlot[static_cast<size_t> (j)] = -2; continue; }

            alive[slot] = 1;
            dying[slot] = 0;
            ch.relActive[static_cast<size_t> (slot)] = 0;
            ch.imgRefSlot[static_cast<size_t> (slot)] = -1;   // new image-reference identity
            ch.imgRefBirth[static_cast<size_t> (slot)] = 0u;
            ++ch.birthGen[static_cast<size_t> (slot)];   // new UI identity
            amp[slot] = 0.0f;
            step[slot] = 0.0f;
            pkSlot[static_cast<size_t> (j)] = slot;
            pkBorn[static_cast<size_t> (j)] = 1;
        }
    };
    birthPass (false);
    birthPass (true);

    // new frequency-sorted order = peaks in ascending frequency
    int no = 0;
    for (int j = 0; j < np; ++j)
        if (pkSlot[static_cast<size_t> (j)] >= 0)
            ch.newOrder[static_cast<size_t> (no++)] = pkSlot[static_cast<size_t> (j)];
    std::swap (ch.order, ch.newOrder);
    ch.orderCount = no;

    // silent / dying slots: finish the fade or clean up
    //
    // Render-cost floor. A slot is DEAD iff alive == 0 && amp == 0 && step == 0
    // (both are zeroed for a cleaned slot just below, and a born slot's rotor state + ramp are
    // re-initialised from the measured phase in updateRotors), so a dead slot's contribution to
    // bank.render() is 0 * Re(z) forever and its rotor never needs to advance. The render loop
    // therefore only has to cover the highest LIVE or still-FADING slot instead of the old
    // roundUp8(bankSize) floor (which iterated all 512 slots every sample, even for one tone:
    // 33-41 % of the default CPU). Slots between the highest live/fading one and bankSize stay
    // covered by `scanTo`, so a birth can never land outside loopCount (births take the lowest
    // free slot, and the alive/amp checks below raise newLoop before this hop renders).
    //
    // A dying slot's exponential decay and cleanup run in applyReleaseStage every output hop;
    // this tick only accounts for the render range. If release was just turned off while a tail
    // was still alive, its slots fall back to the ordinary release-0 one-hop fade here (the
    // stage is skipped at release 0).
    const int scanTo = std::max (ch.loopCount, roundUp8 (bankSize));
    const float invHop = 1.0f / static_cast<float> (hop);
    if (! releaseOn)
        for (int i = 0; i < scanTo; ++i)
            if (alive[i] && dying[i])
            {
                dying[i] = 0;
                ch.relActive[static_cast<size_t> (i)] = 0;
                alive[i] = 0;
            }
    int newLoop = 8;   // bank.render() needs a multiple of 8
    for (int i = 0; i < scanTo; ++i)
    {
        if (alive[i])
        {
            newLoop = std::max (newLoop, roundUp8 (i + 1));
            continue;
        }
        if (std::fabs (amp[i]) < 1.0e-4f) { amp[i] = 0.0f; step[i] = 0.0f; }
        else
        {
            step[i] = -amp[i] * invHop;
            newLoop = std::max (newLoop, roundUp8 (i + 1));
        }
    }
    ch.loopCount = std::min (newLoop, kMaxPartials);
}

// Does the stereo fix apply to this hop? Not at unit speed: the step-8 phase lock is
// already active there, the image is preserved, and the default render must stay bit-identical
// (no staging, no coupling). Not either when a feature deliberately diverges the channels:
// refractor's seeded per-slot detune, clone-spread ghosts, phase decorrelation. Every other
// control (pitch, formant, gate, blur, pluck, comb, limiter, tilt, release) acts identically
// on both channels and keeps working with the fix.
//
// And only for a *shared-content* pair: an "image" is a small difference between two nearly
// identical channels. If L and R carry genuinely different material (e.g. two different
// chords hard-panned apart - the suite's stereo-chord probe) there is no image to preserve,
// and pairing their peaks would couple unrelated partials (measured: it detuned adjacent
// notes and cost that informational 0.5x render 3.9 dB of SNR). The short broadband input
// correlation separates the two cleanly: a tiny image (a level difference or a sub-ms delay)
// stays ~0.99, independent notes ~0, and even a 10 ms delayed copy of this break is -0.48
// (the delay is longer than the material's correlation time) - i.e. already decorrelated
// stereo, which the fix deliberately leaves alone.
//
// The verdict is taken from the content the renderer is reading, not from the newest input.
// In free run at speed < 100 % the playhead is far behind the write head; a DAW pause writes
// silence at the head, and a write-head correlation would switch the fix off while the
// playhead is still in correlated material (the field would widen mid-playback). The window
// therefore ends at the playhead (readPos), clamped to the retained history, and uses the
// number of samples actually available there for its short-window threshold. The decision is
// latched: once on it stays on down to a much lower correlation, so a window straddling the
// edge of the content cannot flap the coupling on and off.
bool SpectralEngine::stereoFixApplies (const Params& p) noexcept
{
    if (diagNoStereoFix) return false;
    // At unit speed the every-hop step-8 phase lock already holds the image and the render
    // must stay bit-identical - except under a frame hold: there the lock is off (the model
    // is frozen between ticks), so the two channels' partials free-run independently and the
    // image drifts until the next tick. A held unit-speed render therefore takes the coupling
    // and image lock at its ticks, gated by the same correlation test.
    if (std::fabs (std::fabs (effSpeed) - 1.0) < 0.01 && p.timeQuant == 0) return false;
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wfloat-equal"
#endif
    // Host-supplied "feature off" APVTS values (exactly 0.0): intentional float comparisons,
    // same convention as updateRotors' needRatio / pluck guards.
    const bool diverges = (p.refractor != 0.0f) || (p.phaseDecorrelation != 0.0f)
                          || (p.cloneAmount > 0.0f && p.cloneSpread != 0.0f);
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
    if (diverges) { stereoFixLatched = false; return false; }
    // A full 4096-sample verdict needs 2048 samples at the playhead; on a shorter window the
    // estimate is noisier (and the stereo-chord probe's short windows reach ~0.54), so the
    // first ~45 ms of content demand a much tighter 0.8 before switching the fix on. Off is
    // the same 0.8/0.5 gate; on releases at 0.35, below any short-window correlated material.
    const int64_t avail = std::min<int64_t> (std::max<int64_t> (0, static_cast<int64_t> (std::floor (readPos)) + 1), 4096);
    const float corr = lrCorrelation();
    const float onThreshold = avail >= 2048 ? 0.5f : 0.8f;
    stereoFixLatched = stereoFixLatched ? (corr >= 0.35f) : (corr > onThreshold);
    return stereoFixLatched;
}

// Normalised broadband L/R correlation over the 4096 input samples ending at the playhead
// (the history is already there; ~8 Mflop/s, i.e. ~0.1 % of one core). Identical channels
// give exactly 1.0 (the same samples), so a mono input always passes. 4096 samples (~85 ms)
// is long enough that two different note sets (the suite's stereo-chord probe, notes
// 20-43 Hz apart) measure below ~0.1, while a tiny image of the drum break stays above 0.98;
// a 1024 window is too short (the chord's windows reach +-0.54). The end is clamped to the
// newest written sample and to non-negative history, so before the first analysis frame the
// estimate is 0 (no verdict) instead of reading the future or the ring's uninitialised past.
float SpectralEngine::lrCorrelation() const noexcept
{
    if (nCh < 2 || writeCount < 256) return 0.0f;   // no verdict from a tiny window
    int64_t end = static_cast<int64_t> (std::floor (readPos));
    end = std::min<int64_t> (end, writeCount - 1);
    if (end < 0) return 0.0f;
    const int64_t avail = std::min<int64_t> (end + 1, 4096);
    if (avail < 256) return 0.0f;
    double lr = 0.0, ll = 0.0, rr = 0.0;
    for (int64_t i = 0; i < avail; ++i)
    {
        const size_t idx = static_cast<size_t> ((end - i) & mask);
        const double l = chan[0]->buf[idx];
        const double r = chan[1]->buf[idx];
        lr += l * r; ll += l * l; rr += r * r;
    }
    const double den = std::sqrt (ll * rr);
    return den > 1.0e-30 ? static_cast<float> (lr / den) : 0.0f;
}

// Step 7b: stereo frequency coupling of matched L/R partials.
//
// The partial FREQUENCIES are a property of the source, not of a channel: a small input
// stereo image (a level difference, a sub-ms inter-channel delay) lives in the per-partial
// amplitude and measured phase, not in the frequency. While the step-8 phase lock is active
// (speed == 1) each channel's rotor is pulled onto its own measured phase every hop, which
// also absorbs that channel's sub-bin frequency-estimate error. The lock must be released
// for any speed != 1 (the analysis phase advances at speed*f while the rotor has to advance
// at f), and then each channel free-runs at its own estimate. The L/R estimates differ by a
// fraction of a bin; that difference integrates over thousands of hops into a large relative
// phase drift. Measured on tests/data/prog-amen-8a.wav at 50 % speed (bank 512, residual 0):
// side/mid -23.6 -> -3.5 dB, L/R correlation 0.994 -> 0.385. A mono input (L == R, hence
// BIT-identical estimates) cannot show it.
//
// The fix couples only the frequencies here: pair peaks across the two ascending lists with a
// merge walk (tolerance ~1 bin / ~1 %) and give both the amplitude-weighted common frequency.
// Amplitudes and measured phases are untouched. The phase lock is NOT re-enabled (it would
// pitch-shift by the speed factor) and the phases are NOT averaged here (that would collapse
// the image). Measured: this alone removes the continuous L/R rate drift but not the
// per-birth phase resets that dominate the same material, which is what step 8b
// (lockStereoImage) restores from the measured relative phase.
//
// Gated by stereoFixApplies() (speed ~1, a deliberate channel divergence, or a decorrelated
// input skip the whole two-pass path: bit-identical defaults). Pitch/formant/gate/... act
// identically on both channels, so they do not gate it. Reverse playback (|speed| != 1) is
// coupled too - the frequency is still a property of the source, not of the playing direction.
// One pair's frequency tolerance. The tolerance is only a cap on a plausible partner: the
// continuous path keeps a pair only when the choice is mutual (matchStereoPeaks), so a dense
// peak list cannot drag two different partials together. A held tick uses the wide 1 bin /
// 1 % cap because its frozen frame is a single measurement and coverage is what keeps the
// held image; a continuous hop needs one bin in the under-resolved low bass and half a bin
// elsewhere, where a full bin can reach the next partial.
static inline float stereoMatchTol (float binHz, float fa, float fb, bool wide)
{
    const float f = std::max (fa, fb);
    if (wide)
        // The held tick re-analyses a frozen frame: both lists are one measurement and the
        // image lock must cover as much of it as possible, so the original 1 bin / 1 % cap
        // applies (it was measured best for the held image).
        return std::max (binHz, 0.01f * f);
    // The L/R estimates of one source agree to a sub-bin fraction that improves as the
    // analysis window covers more cycles: a <2-cycle bass partial needs about one bin, while
    // tens of cycles up high resolve to a small fraction of one. A fixed 1 bin / 1 % is too
    // wide above ~1 kHz, where it can pair two neighbouring partials and impose the wrong
    // frequency and image phase on both.
    return binHz * (f < 250.0f ? 1.0f : 0.5f);
}

int SpectralEngine::matchStereoPeaks (const Channel& a, const Channel& b, float tolScale,
                                      bool greedy)
{
    const int na = a.npPeaks, nb = b.npPeaks;
    for (int k = 0; k < na; ++k) pairA[k] = -1;
    for (int k = 0; k < nb; ++k) pairB[k] = -1;
    if (na <= 0 || nb <= 0) return 0;
    if (greedy)
    {
        // Held-tick pairing: the frame is frozen between ticks, so both lists describe one
        // measurement and coverage matters more than rejecting an ambiguous neighbour. The
        // plain merge keeps every peak the wide tolerance allows.
        int i = 0, j = 0, n = 0;
        while (i < na && j < nb)
        {
            const float fa = a.stFreq[static_cast<size_t> (i)];
            const float fb = b.stFreq[static_cast<size_t> (j)];
            if (std::fabs (fa - fb) <= tolScale * stereoMatchTol (binHz, fa, fb, greedy))
            {
                pairA[i] = j;
                pairB[j] = i;
                ++n; ++i; ++j;
            }
            else if (fa < fb) ++i;
            else              ++j;
        }
        return n;
    }
    // Continuous path: MUTUAL nearest. Both lists are ascending, so one two-pointer pass in
    // each direction finds every peak's nearest partner; a pair survives only when both
    // sides chose each other. A greedy merge can pair a peak with a neighbour that itself
    // prefers another peak, which in a dense spectrum shifts the whole sequence one peak
    // along and puts two different partials on one frequency (and on one image phase).
    int j = 0;
    for (int i = 0; i < na; ++i)
    {
        const float fa = a.stFreq[static_cast<size_t> (i)];
        while (j + 1 < nb
               && std::fabs (fa - b.stFreq[static_cast<size_t> (j + 1)])
                  <= std::fabs (fa - b.stFreq[static_cast<size_t> (j)]))
            ++j;
        const float fb = b.stFreq[static_cast<size_t> (j)];
        pairA[i] = std::fabs (fa - fb) <= tolScale * stereoMatchTol (binHz, fa, fb, greedy) ? j : -1;
    }
    int i = 0;
    for (int k = 0; k < nb; ++k)
    {
        const float fb = b.stFreq[static_cast<size_t> (k)];
        while (i + 1 < na
               && std::fabs (fb - a.stFreq[static_cast<size_t> (i + 1)])
                  <= std::fabs (fb - a.stFreq[static_cast<size_t> (i)]))
            ++i;
        const float fa = a.stFreq[static_cast<size_t> (i)];
        pairB[k] = std::fabs (fb - fa) <= tolScale * stereoMatchTol (binHz, fa, fb, false) ? i : -1;
    }
    int n = 0;
    for (int k = 0; k < na; ++k)
    {
        const int l = pairA[k];
        if (l >= 0 && pairB[l] == k) ++n;
    }
    return n;
}

void SpectralEngine::coupleStereoFrequencies (Channel& a, Channel& b, [[maybe_unused]] const Params& p)
{
    // Called only from renderSample's two-pass branch, i.e. after stereoFixApplies
    // has been checked once for this hop (the correlation there is the expensive part).
    matchStereoPeaks (a, b, 1.0f, p.timeQuant > 0);
    for (int i = 0; i < a.npPeaks; ++i)
    {
        const int j = pairA[i];
        if (j < 0) continue;
        const float fa = a.stFreq[static_cast<size_t> (i)];
        const float fb = b.stFreq[static_cast<size_t> (j)];
        // Identical estimates (a mono input) must stay bit-identical: skip the average
        // (w*f + w*f)/(2w) is not guaranteed to reproduce f exactly in float.
        if (fa < fb || fb < fa)
        {
            const float wa = a.stAmp[static_cast<size_t> (i)];
            const float wb = b.stAmp[static_cast<size_t> (j)];
            const float wsum = wa + wb;
            const float fc = wsum > 0.0f ? (wa * fa + wb * fb) / wsum
                                         : 0.5f * (fa + fb);
            a.stFreq[static_cast<size_t> (i)] = fc;
            b.stFreq[static_cast<size_t> (j)] = fc;
        }
    }
}

// Step 8b: stereo image lock - restore the measured L/R relative phase of matched
// partial pairs on the free-running rotors.
//
// Measured root cause (the frequency coupling alone is not enough): at any speed != 1 the
// step-8 phase lock is off, so each channel's rotor free-runs from its own measured phase at
// birth. The two channels' peak trackers are independent, so a partial is (re)born at
// different hops in L and R, and every birth re-seeds that channel's absolute phase from the
// analysis frame while the rotor's own phase has advanced at a different rate (the analysis
// phase advances at speed*f, the rotor at f). One hop of birth-timing difference therefore
// injects an arbitrary relative phase step between the channels; on a dense drum loop that
// happens several times per hop and the image fully decorrelates. Coupling the frequencies
// removes the *continuous* relative-phase drift but not these per-birth resets, and the
// measured side/mid barely moves (it stays ~-3.6 dB).
//
// What survives all of it is the *relative* phase measured in this hop: m_R/m_L is the
// source's stereo image at the analysis instant. So enforce it once per hop, on the rotor
// states that are about to be rendered:
//     z_R = z_L * q,    q = normalize(m_R / m_L)
// Only R's PHASE is touched; the amplitudes, the rotor rates (already common) and L's
// absolute phase are untouched, so this is not a phase average and it cannot collapse the
// image (a mono input gives q == 1 exactly and is skipped bit-identically). q is averaged
// with a one-pole per R slot before use (the time constant depends on the band and is in
// content time: the low bass averages longer, the high band follows the moving image). The
// two channels' peak phase estimates each carry sub-bin/neighbour-leakage noise, and
// imposing the raw per-hop value would modulate the image with that noise (~3 dB of extra
// side). The state starts at the
// first hop of each (re)born partial.
//
// The measured relative phase is only meaningful for a SHARED partial. A hard-panned line
// (the excerpt's bass is ~12 dB right of L) leaves a weak leakage/estimate in the other
// channel, whose phasor is noise; imposing that on the panned channel steps its rotor every
// time the pair or the estimate changes - the one-sided click at non-unit speed. A pair is
// therefore locked only when both measured amplitudes are above kImageMinAmp and within
// kImageAmpRatio (6 dB); otherwise the destination keeps its own measured phase (the rotor
// updateRotors just installed). Pan is not image.
//
// Gated by stereoFixApplies() (unit speed: the step-8 lock already keeps the image and the
// render is bit-identical; deliberate channel divergence; decorrelated input). Pitch/
// formant/gate/... act identically on both channels and keep working (q still carries the
// image).
void SpectralEngine::lockStereoImage (Channel& ref, Channel& dst, const Params& p)
{
    // Called only from renderSample's two-pass branch (stereoFixApplies is checked
    // there once per hop; the correlation is the expensive part).
    // The q one-pole runs once per tick under a frame hold; a held frame applies exactly the
    // image it measured at that tick (there is no measurement between ticks to smooth).
    const float dtSec = p.timeQuant > 0
        ? static_cast<float> (holdPeriodHopsFor (p.timeQuant, p.bpm, fs, hop)) * static_cast<float> (hop)
              / static_cast<float> (fs)
        : static_cast<float> (hop) / static_cast<float> (fs);
    auto smearAt = [&] (float f)
    {
        // A held tick applies the image it measured at that tick; the frozen model cannot
        // use a smoothed value between ticks, so the tick is exact.
        if (p.timeQuant > 0) return 1.0f;
        const float tc = f < 250.0f ? kImageSmearLow : (f < 1000.0f ? kImageSmearMid : kImageSmearHigh);
        // The time constants are CONTENT time: a 200 % render covers twice the material per
        // output hop, so its image average must be shorter in wall time; 50 % is longer. A
        // fixed wall-time average lags the image at 200 % and under-averages at 50 %.
        const float sp = std::max (0.05f, static_cast<float> (std::fabs (effSpeed)));
        return 1.0f - std::exp (-dtSec * sp / tc);
    };
    auto& zr = dst.bank.zr;
    auto& zi = dst.bank.zi;
    auto& lr = ref.bank.zr;
    auto& li = ref.bank.zi;

    // Test-only coverage: how much of each band's rendered peak list the lock can even see.
    auto bandOf = [] (float hz) { return hz < 150.0f ? 0 : (hz < 1000.0f ? 1 : 2); };
    for (int j = 0; j < ref.npPeaks; ++j)
        ++imageLockPeaks[0][bandOf (ref.stFreq[static_cast<size_t> (j)])];
    for (int j = 0; j < dst.npPeaks; ++j)
        ++imageLockPeaks[1][bandOf (dst.stFreq[static_cast<size_t> (j)])];

    matchStereoPeaks (ref, dst, 1.0f, p.timeQuant > 0);
    for (int i = 0; i < ref.npPeaks; ++i)
    {
        const int j = pairA[i];
        if (j < 0) continue;
        const float fa = ref.stFreq[static_cast<size_t> (i)];
        const float fb = dst.stFreq[static_cast<size_t> (j)];
        // Shared-pair amplitude gate (see above). The measured amplitudes are the
        // source's own image; a panned pair fails the ratio and its phase is left alone.
        const float aL = ref.stAmp[static_cast<size_t> (i)];
        const float aR = dst.stAmp[static_cast<size_t> (j)];
        const float aLo = std::min (aL, aR);
        const float aHi = std::max (aL, aR);
        if (aHi >= kImageMinAmp)
        {
            const int histBin = std::min (9, static_cast<int> (10.0f * aLo / aHi));
            ++imageLockRatioHist[histBin];
        }
        const bool gated = (aHi < kImageMinAmp || aLo < kImageAmpRatio * aHi);
        const int band = bandOf (fa);
        ++imageLockMatched[band];
        if (gated) { ++imageLockSkipped; ++imageLockBandSkipped[band]; }
        else       { ++imageLockApplied; ++imageLockBandApplied[band]; }

        const int sa = ref.stSlot[static_cast<size_t> (i)];
        const int sb = dst.stSlot[static_cast<size_t> (j)];
        if (sa >= 0 && sb >= 0)
        {
            const float ar = ref.stCr[static_cast<size_t> (i)];
            const float ai = ref.stCi[static_cast<size_t> (i)];
            const float br = dst.stCr[static_cast<size_t> (j)];
            const float bi = dst.stCi[static_cast<size_t> (j)];
            // Identical measured phasors (mono input, L == R): the rotors are already
            // identical. Skip so the mono path stays bit-identical (and no 1-ulp drift).
            if (ar < br || br < ar || ai < bi || bi < ai)
            {
                // q = normalize(m_R / m_L) = normalize(conj(m_L) * m_R)
                float qr = br * ar + bi * ai;
                float qi = bi * ar - br * ai;
                const float qn0 = std::sqrt (qr * qr + qi * qi);
                if (qn0 > 1.0e-20f)
                {
                    const float inv0 = 1.0f / qn0;
                    qr *= inv0; qi *= inv0;

                    // Trace state, captured before the q update (test-only).
                    const bool trace = diagImageLockTrace;
                    const float zrOld = zr[static_cast<size_t> (sb)];
                    const float ziOld = zi[static_cast<size_t> (sb)];
                    const float qrawA = trace ? std::atan2 (qi, qr) : 0.0f;
                    const float rotA = trace
                        ? std::atan2 (ziOld * lr[static_cast<size_t> (sa)] - zrOld * li[static_cast<size_t> (sa)],
                                      zrOld * lr[static_cast<size_t> (sa)] + ziOld * li[static_cast<size_t> (sa)])
                        : 0.0f;
                    const int since = dst.imgSinceWrite[static_cast<size_t> (sb)];
                    const bool refChanged = dst.imgRefSlot[static_cast<size_t> (sb)] >= 0
                                         && (dst.imgRefSlot[static_cast<size_t> (sb)] != sa
                                             || dst.imgRefBirth[static_cast<size_t> (sb)]
                                                != ref.birthGen[static_cast<size_t> (sa)]);

                    // The q one-pole runs for EVERY matched pair, gated or not. Only the
                    // phase write below is gated. Leaving a skipped pair's stored q
                    // stale would make the first re-admitted hop apply a far-off q and
                    // correct it over several hops (the centered low-frequency step);
                    // warm, the state already tracks the measured image and re-entry is
                    // a small correction.
                    float& sr = dst.imgCr[static_cast<size_t> (sb)];
                    float& si = dst.imgCi[static_cast<size_t> (sb)];
                    uint8_t& ok = dst.imgOk[static_cast<size_t> (sb)];
                    if (!ok || dst.stBorn[static_cast<size_t> (j)] != 0)
                    {
                        sr = qr; si = qi; ok = 1;
                    }
                    else
                    {
                        const float sm = smearAt (fa);
                        sr += sm * (qr - sr);
                        si += sm * (qi - si);
                    }
                    const float qn = std::sqrt (sr * sr + si * si);
                    if (qn > 1.0e-20f)
                    {
                        const float inv = 1.0f / qn;
                        qr = sr * inv; qi = si * inv;
                    }
                    else
                    {
                        qr = 1.0f; qi = 0.0f;
                    }

                    if (gated)
                    {
                        ++imageLockQWarmSkipped;
                        ++dst.imgSinceWrite[static_cast<size_t> (sb)];
                    }
                    else
                    {
                        const float zr0 = lr[static_cast<size_t> (sa)];
                        const float zi0 = li[static_cast<size_t> (sa)];
                        const float nr = zr0 * qr - zi0 * qi;
                        const float ni = zr0 * qi + zi0 * qr;
                        // Desired absolute phase correction for this hop. Rather than
                        // overwriting the rotor state at the hop boundary (a waveform step),
                        // the correction is spread over the coming hop by rotating the
                        // slot's per-sample increment: phase stays continuous and the next
                        // hop starts from the aligned state.
                        const double fullStep = std::atan2 (ni * zrOld - nr * ziOld,
                                                            nr * zrOld + ni * ziOld);
                        const float corr = static_cast<float> (fullStep);
                        // A pair whose L reference identity changed has a DIFFERENT absolute
                        // phase reference (the old slot free-ran since its own birth). Adopt
                        // the new reference but skip this hop's correction; R keeps its
                        // continuous rotor, and the next hop (same reference) applies only
                        // the small per-hop alignment.
                        const bool holdRef = (dst.stBorn[static_cast<size_t> (j)] == 0) && refChanged;
                        dst.imgRefSlot[static_cast<size_t> (sb)] = sa;
                        dst.imgRefBirth[static_cast<size_t> (sb)] = ref.birthGen[static_cast<size_t> (sa)];
                        if (holdRef)
                        {
                            ++dst.imgSinceWrite[static_cast<size_t> (sb)];
                        }
                        else
                        {
                            if (trace)
                            {
                                // Rank by the waveform-equivalent correction (radians times
                                // amplitude), so a quiet high partial's pi flip does not hide
                                // the audible event.
                                const double score = std::fabs (corr) * double (aR);
                                const double worstScore = std::fabs (imageLockWorst.stepRad)
                                                        * double (imageLockWorst.amp);
                                double qe = double (qrawA) - double (rotA);
                                while (qe > kPi)  qe -= kTwoPi;
                                while (qe < -kPi) qe += kTwoPi;
                                ImageLockTraceEvent ev;
                                ev.stepRad = corr;
                                ev.rawStepRad = fullStep;
                                ev.qErrRad = qe;
                                ev.time = double (writeCount - latency) / fs;
                                ev.freq = fa;
                                ev.amp = aR;
                                ev.hopsSinceWrite = since;
                                ev.refChanged = refChanged ? 1 : 0;
                                imageLockWrites.push_back (ev);
                                if (score > worstScore)
                                    imageLockWorst = ev;
                            }
                            dst.imgSinceWrite[static_cast<size_t> (sb)] = 0;
                            const size_t ssb = static_cast<size_t> (sb);
                            if (p.timeQuant > 0)
                            {
                                // A frame hold spreads the correction over the coming held
                                // hops through the rotor increment (applyHeldPitch); a
                                // state write here would step the waveform at the tick.
                                // The reference's own pending correction is added so the
                                // pair's relative motion is exactly the image correction
                                // while both channels still follow their measured phase.
                                dst.imgCorr[ssb] = ref.imgCorr[static_cast<size_t> (sa)] + corr;
                            }
                            else if (p.pitchGlide == PitchGlide::hold)
                            {
                                // Spread the correction over the first half of the hop, not
                                // the whole hop: the rotor is aligned for the second half,
                                // so the image does not lag by a full hop. The base
                                // increment is the normal free-run rotation; only the
                                // extra phase is front-loaded.
                                constexpr int Q = kPitchGlideSegments / 2;
                                const float rr0 = dst.bank.rr[ssb], ri0 = dst.bank.ri[ssb];
                                const float segLen = static_cast<float> (hop)
                                                   / static_cast<float> (kPitchGlideSegments);
                                for (int k = 0; k < kPitchGlideSegments; ++k)
                                {
                                    const float extra = k < Q ? corr / static_cast<float> (Q) : 0.0f;
                                    float ss, cc;
                                    fastSinCos (extra / segLen, ss, cc);
                                    const size_t at = static_cast<size_t> (sb * kPitchGlideSegments + k);
                                    dst.glideRr[at] = rr0 * cc - ri0 * ss;
                                    dst.glideRi[at] = rr0 * ss + ri0 * cc;
                                }
                                if (dst.glideCount < kMaxPartials)
                                    dst.glideSlots[static_cast<size_t> (dst.glideCount++)] = sb;
                                dst.bank.rr[ssb] = dst.glideRr[ssb * kPitchGlideSegments];
                                dst.bank.ri[ssb] = dst.glideRi[ssb * kPitchGlideSegments];
                            }
                            else
                            {
                                // A ramped pitch path already owns the sub-block table; keep
                                // its increments and add the image correction uniformly over
                                // the hop.
                                const float ang = corr / static_cast<float> (hop);
                                float ss, cc;
                                fastSinCos (ang, ss, cc);
                                const float rr0 = dst.bank.rr[ssb], ri0 = dst.bank.ri[ssb];
                                dst.bank.rr[ssb] = rr0 * cc - ri0 * ss;
                                dst.bank.ri[ssb] = rr0 * ss + ri0 * cc;
                                for (int gi = 0; gi < dst.glideCount; ++gi)
                                {
                                    if (dst.glideSlots[static_cast<size_t> (gi)] != sb) continue;
                                    for (int k = 0; k < kPitchGlideSegments; ++k)
                                    {
                                        const size_t at = static_cast<size_t> (sb * kPitchGlideSegments + k);
                                        const float gr = dst.glideRr[at], gii = dst.glideRi[at];
                                        dst.glideRr[at] = gr * cc - gii * ss;
                                        dst.glideRi[at] = gr * ss + gii * cc;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

void SpectralEngine::updateRotors (Channel& ch, int np, const Params& p)
{
    auto& bank = ch.bank;
    float* amp = bank.amp.data();
    float* step = bank.step.data();
    ch.glideCount = 0;   // linear/cubic refill this pass list; step/hold leave it empty

    // Reverse playback is the time-mirror of forward playback, so the rotor is
    // mirrored as well. Walking the playhead backwards traverses every analysis frame in
    // decreasing time, so the measured phase advances at -f while the default (+f) rotor
    // advances at +f: the error grows by ~2*2*pi*f*hop per hop, which is why the phase lock
    // used to be released for ANY speed != 1. Instead, at negative speed the rotor's
    // per-sample / per-hop rotation is conjugated (-f) and the lock is kept whenever
    // |effSpeed| == 1: the partials then reconstruct the same waveform, as a function of the
    // input content, as the forward render - which is exactly what the time-reversed output
    // has to be. Measured (section 3c): clicks now focus into their true impulse.
    // dirWeight is the requested transport direction (renderSample flips it at 0 % and
    // conjugates the rotor state there), so it stays consistent with the analysis at a clamp.
    const bool rev = dirWeight < 0.0f;
    // The speed term is the unit-speed (hard-lock) factor. It steps when a moving speed
    // crosses |1| (the 0.01-wide window) or when the playhead clamps to 1.0x at the end of
    // the history; applying the accumulated phase error in that one hop is a click. It is
    // one-pole smoothed with the pitch term below (the first hop that applies a lock seeds
    // it at its target, so a constant speed reproduces the original render exactly).
    const float lockS = diagForceLock
        ? 1.0f
        : std::clamp (1.0f - static_cast<float> (std::fabs (std::fabs (effSpeed) - 1.0)) / 0.01f, 0.0f, 1.0f);
    // lockP fades with the PITCH offset only. Formant is an amplitude-envelope
    // warp (step 4, Shaping.cpp) and leaves every partial frequency at its measured value,
    // so it must not release the hard phase lock (that would fight the reconstruction).
    const float lockP = std::clamp (1.0f - std::fabs (p.pitchSemis) / 0.02f, 0.0f, 1.0f);
    const float lockR = std::clamp (1.0f - p.refractor * 1800.0f, 0.0f, 1.0f);
    // The != 0.0f tests are intentional: pitchSemis/refractor are host-supplied APVTS
    // values where exactly 0.0 means "feature off / no-op" — not float-math results.
    const bool cloneOn = p.cloneAmount > 0.0f;
    const bool blurOn  = p.blurAmount > 0.0f;
    const bool anyGhost = cloneOn || blurOn;
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wfloat-equal"
#endif
    const bool needRatio = (p.pitchSemis != 0.0f) || (p.refractor != 0.0f)
                           || (cloneOn && p.cloneSpread != 0.0f);
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
    const float invFs = static_cast<float> (1.0 / fs);
    const float invHop = 1.0f / static_cast<float> (hop);
    const float maxC = 0.49f;   // cycles/sample
    // Spectral-gate gain: one-pole towards the frame's strong/weak target with a
    // fixed time constant (kGateSmearSeconds), so a crossing fades over ~the analysis window
    // instead of stepping in one hop. cutoff == 0 is the exact no-op path (no read, no write).
    const bool gateOn = p.cutoff > 0.0f;
    // Ramped pitch modes install sub-block increments; hold keeps the single
    // per-hop increment path above untouched.
    const bool glideOn = p.pitchGlide == PitchGlide::linear || p.pitchGlide == PitchGlide::cubic;
    // Quantization. Both controls default off, and the blocks below are then
    // skipped entirely, so the default rotor path (and its golden render) is exactly the
    // pre-feature code. The pitch grid dial maps to an integer number of divisions per
    // octave once per hop; holdOn is the global frame hold. When holdOn
    // is set the inter-frame pitch lives in renderSample's applyHeldPitch (single per-hop
    // increment, no sub-block glide, no phase pull), so the per-hop ramp branch below is
    // bypassed.
    const bool gridOn = p.pitchQuant > 0.0f;
    const bool holdOn = p.timeQuant > 0;
    const float gateSmooth = gateOn
        ? 1.0f - std::exp (-static_cast<float> (hop) / (kGateSmearSeconds * static_cast<float> (fs)))
        : 0.0f;
    // Spectral comb: a smooth, deterministic AMPLITUDE comb. Each
    // partial's amplitude target is multiplied by
    //     gain_j = 1 - depth * 0.5 * (1 - cos(2*pi*notches*log2(fEff_j/ref) + combPhase))
    // so partials near the notch frequencies are attenuated and the rest pass at unity. It is
    // a pure gain: no rotor rotation, hence no frequency shift, no ring modulation and no
    // hop-rate phase sidebands. combPhase is advanced once per hop in renderSample (Rate) and
    // moves the notch pattern in log-frequency. sweep 0 skips the block (exact no-op).
    const bool combOn = p.combSweep > 0.0f;
    const float combDepth = combOn ? std::clamp (p.combSweep, 0.0f, 1.0f) : 0.0f;
    const float combNotches = static_cast<float> (std::clamp (p.combNotches, 1, 16));
    const float combInvRef = 1.0f / kCombRefHz;
    constexpr float kLog2e = 1.4426950408889634f;

    // The rotor update is split into passes so the per-peak trig runs 8-wide:
    //   A: effective frequency, hop angle, and the unit-rotor normalisation;
    //   B: the two fastSinCos batches (rotor rotation + hop phase) and the fastAtan2 batch;
    //   C: the per-partial state / amplitude / gate update.
    // Every stored value follows the original scalar operation order and the SIMD helpers are
    // bit-identical (SpectralMath.h), so the rendered audio is unchanged.
    // Does this hop contain a peak the phase lock actually corrects (a tracked,
    // non-ghost partial)? Only then is the smoothed lock weight seeded (see the update after
    // this pass): the very first hops after reset() contain only births, whose phase is seeded
    // from the measurement anyway, so their lock weight is irrelevant and must not seed a
    // stale value into the one-pole.
    bool anyLockable = false;
    for (int j = 0; j < np; ++j)
    {
        const size_t sj = static_cast<size_t> (j);
        const int s = pkSlot[sj];
        if (s < 0)
        {
            rotEff[sj] = 0.0f; rotAng[sj] = 0.0f; rotHop[sj] = 0.0f; rotDr[sj] = 0.0f; rotDi[sj] = 0.0f;
            continue;
        }

        // A ghost peak has no measured phase of its own (it is a synthesised
        // copy), so its rotor free-runs at its own frequency: the phase lock is disabled
        // below. This applies to blur-diffusion ghosts too, hence anyGhost.
        const bool ghost = anyGhost && pkGhost[sj] != 0;

        const float f = pkFreq[sj];
        float fEff = f;
        if (needRatio)
        {
            // only pitch / refractor / clone-spread detune change the rotor
            // frequency. Formant is an amplitude-envelope warp (step 4) and is NOT here:
            // pitch and formant are independent (pitch -12 + formant +12 does not cancel).
            // ghost clones add their seeded spread detune here (mirrored per
            // channel by ch.cloneSign); originals keep the exact same operand.
            float semis = p.pitchSemis + detune[static_cast<size_t> (s)] * p.refractor * 36.0f;
            if (pkGhost[sj] == 1 && p.cloneSpread > 0.0f)
                semis += detune[static_cast<size_t> (s)] * p.cloneSpread * kCloneMaxDetuneSt * ch.cloneSign;
            fEff *= std::exp2 (semis * (1.0f / 12.0f));
        }

        const bool born = pkBorn[sj] != 0;
        // The pitch grid already snapped the measured source (step 6p, applyPitchGrid).
        // The stored per-peak offset only releases the hard phase lock by exactly the amount
        // the snap moved the partial: a locked partial would otherwise be pulled straight back
        // onto its measured frequency and the grid would be inaudible. The grid never touches
        // fEff here, so the pitch / refractor / clone transforms stay on top of the snapped
        // source. Ghosts carry offset 0 (they are built from the snapped source and free-run).
        float lockQ = 1.0f;
        if (gridOn)
            lockQ = std::clamp (1.0f - std::fabs (pkGridSemis[sj]) / 0.02f, 0.0f, 1.0f);
        rotLock[sj] = lockQ;

        const float fEffC = std::clamp (fEff * invFs, 5.0f * invFs, maxC);
        if (!born && !ghost)
            anyLockable = true;   // this hop's lock weight is actually applied
        const float prev = ch.prevEffC[static_cast<size_t> (s)];
        const float prev2 = ch.prevEffC2[static_cast<size_t> (s)];
        ch.prevEffC[static_cast<size_t> (s)] = fEffC;
        // A born slot has no older measurement: clamp the cubic history to the
        // new measurement, exactly like prevEffC (whose born path is fAvgC = fEffC).
        ch.prevEffC2[static_cast<size_t> (s)] = born ? fEffC : prev;
        ch.trkFreq[static_cast<size_t> (s)] = f;
        // Last reliable rendered frequency (release > 0 only): only while the measured peak
        // is within 12 dB (0.25x) of the slot's recent level. The window truncation at the very end
        // of a fade biases the estimate (measured: 440 -> 402 Hz over the last few hops), and
        // the dying tail must continue at the pitch the partial actually had.
        if (p.release > 0.0f)
        {
            float& rfq = ch.slotRefFreq[static_cast<size_t> (s)];
            const float ref = ch.slotRefAmp[static_cast<size_t> (s)];
            if (! (rfq > 0.0f) || ! (ref > 0.0f) || std::fabs (pkAmp[sj]) > 0.25f * ref)
                rfq = fEff;
        }
        // Store the frame target per partial. Between ticks the rendered pitch is
        // interpolated between the last two of these. Hold's flat value is the mid-hop
        // average (0.5*(prev tick + this tick)); Glide/Smooth land on the raw rendered
        // measurement. A born slot (or the first tick after enable/reset/seek) seeds the
        // previous endpoint from itself, so no bogus ramp is heard from 0 Hz.
        if (holdOn)
        {
            float targetHz = fEff;
            if (p.pitchGlide == PitchGlide::hold && !born && prev > 0.0f)
                targetHz = 0.5f * (prev * static_cast<float> (fs) + fEff);
            const bool seed = born || !holdFramesValid;
            ch.frameFreqPrev[static_cast<size_t> (s)] = seed ? targetHz : ch.frameFreq[static_cast<size_t> (s)];
            ch.frameFreq[static_cast<size_t> (s)] = targetHz;
        }
        ch.renderFreq[static_cast<size_t> (s)] = fEff;   // UI view: the rendered Hz

        // Per-hop pitch path. `cyc` is the total phase advance over the hop in
        // cycles: the phase lock predicts with frac(cyc), so for the ramped modes it must be
        // the INTEGRAL of the path (not the endpoint or the mid-point only). Hold is the
        // original path verbatim (bit-identical default).
        float fAvgC;
        double cyc;
        if (p.pitchGlide == PitchGlide::hold || ghost || holdOn)
        {
            // A blur/clone ghost always takes the constant per-hop increment: its
            // phase is re-anchored to the source every hop, so a ramped sub-block increment
            // would fight that anchor. (The default hold path is unchanged.) With a
            // frame hold on, the per-hop glide is replaced by the inter-frame interpolation in
            // applyHeldPitch; this branch just keeps a plain per-hop increment.
            fAvgC = born ? fEffC : 0.5f * (prev + fEffC);
            cyc = static_cast<double> (fAvgC) * hop;
        }
        else   // linear / cubic
        {
            constexpr int S = kPitchGlideSegments;
            const float a = born ? fEffC : prev;   // start of the hop
            const float b = fEffC;                 // end of the hop
            float segF[S];
            float integral;                        // mean cycles/sample over the hop
            if (born)
            {
                for (int k = 0; k < S; ++k) segF[k] = fEffC;
                integral = fEffC;
            }
            else if (p.pitchGlide == PitchGlide::linear)
            {
                integral = 0.5f * (a + b);
                for (int k = 0; k < S; ++k)
                {
                    const float t = (static_cast<float> (k) + 0.5f) / static_cast<float> (S);
                    segF[k] = a + (b - a) * t;
                }
            }
            else
            {
                // C1 cubic Hermite through the last three measurements. The
                // tangents are the backward differences at the two knots (a - prev2 and
                // b - a): both are already known, and the same knot tangent is reused by the
                // next hop, so value AND slope stay continuous across hop boundaries.
                const float m0 = a - prev2;   // per-hop slope at the start knot
                const float m1 = b - a;       // per-hop slope at the end knot
                integral = 0.5f * (a + b) + (m0 - m1) * (1.0f / 12.0f);
                float sum = 0.0f;
                for (int k = 0; k < S; ++k)
                {
                    const float t = (static_cast<float> (k) + 0.5f) / static_cast<float> (S);
                    const float t2 = t * t, t3 = t2 * t;
                    const float h00 = 2.0f * t3 - 3.0f * t2 + 1.0f;
                    const float h10 = t3 - 2.0f * t2 + t;
                    const float h01 = -2.0f * t3 + 3.0f * t2;
                    const float h11 = t3 - t2;
                    segF[k] = h00 * a + h10 * m0 + h01 * b + h11 * m1;
                    sum += segF[k];
                }
                // The constant sub-block increments must sum to the exact path integral at
                // a whole number of periods, otherwise the rotor would gain a per-hop phase
                // error and the lock error would creep. The midpoint rule is already exact
                // for linear; this small shared correction makes it exact for cubic as well.
                const float corr = integral - sum / static_cast<float> (S);
                for (int k = 0; k < S; ++k) segF[k] += corr;
            }
            fAvgC = integral;
            cyc = static_cast<double> (integral) * hop;
            for (int k = 0; k < S; ++k)
                ch.glideAng[static_cast<size_t> (s * S + k)] = (kTwoPi * segF[k]) * dirWeight;
            if (ch.glideCount < kMaxPartials)
                ch.glideSlots[static_cast<size_t> (ch.glideCount++)] = s;
        }

        rotEff[sj] = fEff;
        // dirWeight applies the transport direction to the rotation angle. It is exactly
        // +1 forward and -1 in reverse; the state was conjugated at the direction flip, so
        // reversing here keeps the rendered real waveform continuous.
        rotAng[sj] = (kTwoPi * fAvgC) * dirWeight;
        const float frac = static_cast<float> (cyc - std::floor (cyc));
        rotHop[sj] = kTwoPi * frac;

        // Non-born: normalise the unit rotor state (the predicted state and the phase error
        // below read it). Born: pass C writes the state from the measured phase.
        if (!born)
        {
            float zr = bank.zr[static_cast<size_t> (s)];
            float zi = bank.zi[static_cast<size_t> (s)];
            const float nrm = 1.0f / std::sqrt (zr * zr + zi * zi + 1.0e-30f);
            zr *= nrm; zi *= nrm;
            bank.zr[static_cast<size_t> (s)] = zr;
            bank.zi[static_cast<size_t> (s)] = zi;
        }
    }

    // Smooth the EFFECTIVE lock factors per channel over kLockSmearSeconds.
    // The hard lock windows are only |pitch| < 0.02 st and ||speed| - 1| < 0.01 wide, so a
    // sweep through 0 pitch or through unit speed (or the playhead clamping to 1.0x) engages
    // the lock for a single hop and applies the whole accumulated phase error in that hop
    // (delta = lockW * e / hop): a one-hop frequency blip, audible as a click at every
    // crossing. One-pole smoothing spreads the correction over ~11 hops. At the defaults
    // (pitch 0, speed 1, refractor 0) both targets are exactly 1 and the one-poles stay
    // exactly 1. The first hop that actually applies a lock (a tracked partial exists) is
    // seeded AT that hop's target, so a constant pitch/speed reproduces the original audio
    // exactly; the refractor term is left unsmoothed, so every constant refractor render is
    // bit-identical too.
    const float lockSmear = 1.0f - std::exp (-static_cast<float> (hop)
                                            / (kLockSmearSeconds * static_cast<float> (fs)));
    if (!ch.lockPInit)
    {
        if (anyLockable) { ch.lockPSmooth = lockP; ch.lockPInit = true; }
    }
    else
        ch.lockPSmooth += lockSmear * (lockP - ch.lockPSmooth);
    if (!ch.lockSInit)
    {
        if (anyLockable) { ch.lockSSmooth = lockS; ch.lockSInit = true; }
    }
    else
        ch.lockSSmooth += lockSmear * (lockS - ch.lockSSmooth);
    const float lockW = ch.lockSSmooth * ch.lockPSmooth * lockR;

    // ---- B. trig batches -------------------------------------------------------------------
#if defined(__AVX2__)
    {
        int j = 0;
        for (; j + 7 < np; j += 8)
        {
            fastSinCos8 (rotAng.data() + j, rotSw.data() + j, rotCw.data() + j);
            fastSinCos8 (rotHop.data() + j, rotSp.data() + j, rotCp.data() + j);
        }
        for (; j < np; ++j)
        {
            fastSinCos (rotAng[static_cast<size_t> (j)], rotSw[static_cast<size_t> (j)], rotCw[static_cast<size_t> (j)]);
            fastSinCos (rotHop[static_cast<size_t> (j)], rotSp[static_cast<size_t> (j)], rotCp[static_cast<size_t> (j)]);
        }
        // Reverse playback conjugates the hop prediction (the rotor rotation itself already
        // carries the transport direction via rotAng); negate the batched hop sin values
        // before both the predicted state and pass C use them.
        if (rev)
            for (int rj = 0; rj < np; ++rj)
                rotSp[static_cast<size_t> (rj)] = -rotSp[static_cast<size_t> (rj)];
        // phase-error operands for the non-born peaks, then one atan2 batch
        for (int pj = 0; pj < np; ++pj)
        {
            const size_t sj = static_cast<size_t> (pj);
            const int s = pkSlot[sj];
            if (s < 0 || pkBorn[sj] != 0) { rotDr[sj] = 0.0f; rotDi[sj] = 0.0f; continue; }
            const float zr = bank.zr[static_cast<size_t> (s)];
            const float zi = bank.zi[static_cast<size_t> (s)];
            const float cp = rotCp[sj], sp = rotSp[sj];
            const float cr = pkCr[sj], ci = pkCi[sj];
            const float pr = zr * cp - zi * sp;
            const float pi = zr * sp + zi * cp;
            rotDr[sj] = cr * pr + ci * pi;
            rotDi[sj] = ci * pr - cr * pi;
        }
        int j2 = 0;
        for (; j2 + 7 < np; j2 += 8)
            fastAtan2x8 (rotDi.data() + j2, rotDr.data() + j2, rotE.data() + j2);
        for (; j2 < np; ++j2)
            rotE[static_cast<size_t> (j2)] = fastAtan2 (rotDi[static_cast<size_t> (j2)], rotDr[static_cast<size_t> (j2)]);
    }
#else
    for (int j = 0; j < np; ++j)
    {
        const size_t sj = static_cast<size_t> (j);
        fastSinCos (rotAng[sj], rotSw[sj], rotCw[sj]);
        fastSinCos (rotHop[sj], rotSp[sj], rotCp[sj]);
    }
    if (rev)
        for (int j = 0; j < np; ++j)
            rotSp[static_cast<size_t> (j)] = -rotSp[static_cast<size_t> (j)];
    for (int j = 0; j < np; ++j)
    {
        const size_t sj = static_cast<size_t> (j);
        const int s = pkSlot[sj];
        rotE[sj] = 0.0f;
        if (s >= 0 && pkBorn[sj] == 0)
        {
            const float zr = bank.zr[static_cast<size_t> (s)];
            const float zi = bank.zi[static_cast<size_t> (s)];
            const float cp = rotCp[sj], sp = rotSp[sj];
            const float cr = pkCr[sj], ci = pkCi[sj];
            const float pr = zr * cp - zi * sp;
            const float pi = zr * sp + zi * cp;
            rotE[sj] = fastAtan2 (ci * pr - cr * pi, cr * pr + ci * pi);
        }
    }
#endif

    // ---- C. per-partial state, phase lock, ramp -------------------------------------------
    for (int j = 0; j < np; ++j)
    {
        const size_t sj = static_cast<size_t> (j);
        const int s = pkSlot[sj];
        if (s < 0) continue;

        const bool ghost = anyGhost && pkGhost[sj] != 0;
        const bool born = pkBorn[sj] != 0;
        ch.slotRank[static_cast<size_t> (s)] = j;   // last rank: the dying tail's Pluck shape
        // Display metadata for takeSpectrumView (never read by the audio path).
        ch.slotGhost[static_cast<size_t> (s)] = ghost ? pkGhost[sj] : static_cast<uint8_t> (0);
        ch.slotGhostKey[static_cast<size_t> (s)] = ghost ? pkGhostKey[sj] : -1;
        ch.ghostQr[static_cast<size_t> (s)] = pkGhostQr[sj];
        ch.ghostQi[static_cast<size_t> (s)] = pkGhostQi[sj];
        ch.ghostQOk[static_cast<size_t> (s)] = pkGhostQOk[sj];

        // Reverse playback: the conjugated rotor sin values were applied to the
        // batches in pass B, so the phase lock and the born state see the same values as the
        // scalar original. cr/ci keep the measured (forward) convention.
        const float sw = rotSw[sj], cw = rotCw[sj];
        const float sp = rotSp[sj], cp = rotCp[sj];

        const float cr = pkCr[sj];
        const float ci = pkCi[sj];

        const bool seedPhase = born;   // blur ghosts free-run like clones; the image lock fixes only R
        float rr, ri;
        float delta = 0.0f;
        if (seedPhase)
        {
            // start so that the state at the END of the hop equals the measured phase
            bank.zr[static_cast<size_t> (s)] = cr * cp + ci * sp;
            bank.zi[static_cast<size_t> (s)] = ci * cp - cr * sp;
            rr = cw; ri = sw;
        }
        else
        {
            const float e = rotE[sj];

            // ghosts free-run: no phase correction (their "measured phase" is the
            // source's, which advances at the wrong rate and would pull the clone off-pitch).
            // a blur ghost is re-anchored above, so its phase is not corrected here.
            // rotLock releases the lock for a grid detune / fades it across a hold;
            // it is exactly 1.0 on the default path, so the arithmetic is unchanged there.
            delta = ghost ? 0.0f : lockW * rotLock[sj] * e * invHop;
            // While the unit-speed lock is still ramping (a moving speed crossing |1| or the
            // end-of-history clamp to 1.0x), the stored phase error can be large. Correct it
            // at a bounded rate so it becomes a short glide instead of a one-hop phase jump.
            // lockSSmooth is seeded at 1 at the defaults, so this never touches a unit-speed
            // render.
            if (ch.lockSSmooth < 1.0f)
            {
                const float maxDelta = kLockMaxRateHz * kTwoPi * invFs;
                delta = std::clamp (delta, -maxDelta, maxDelta);
            }
            if (holdOn)
            {
                // A frame hold freezes the model between ticks, so the correction accumulated
                // since the last tick is large; applying it over the tick hop would be a
                // frequency blip and writing the state would step the waveform. Store the
                // whole correction and let applyHeldPitch spread it over the coming held hops
                // (a continuous phase advance), so the tick is phase-continuous.
                ch.imgCorr[static_cast<size_t> (s)] = delta * static_cast<float> (hop);
                rr = cw; ri = sw;
            }
            else
            {
                const float cd = 1.0f - 0.5f * delta * delta;
                const float sd = delta * (1.0f - delta * delta * (1.0f / 6.0f));
                rr = cw * cd - sw * sd;
                ri = cw * sd + sw * cd;
            }
        }
        if (glideOn && ! ghost)
        {
            // One unit increment per sub-block. The phase-lock correction is the
            // same constant per-sample delta as the hold path, so its total over the hop
            // (delta * hop) is unchanged; the ramp's integral went into rotHop above.
            constexpr int S = kPitchGlideSegments;
            const float cd = 1.0f - 0.5f * delta * delta;
            const float sd = delta * (1.0f - delta * delta * (1.0f / 6.0f));
            const size_t base = static_cast<size_t> (s * S);
            for (int k = 0; k < S; ++k)
            {
                float sn, cs;
                fastSinCos (ch.glideAng[base + static_cast<size_t> (k)], sn, cs);
                ch.glideRr[base + static_cast<size_t> (k)] = cs * cd - sn * sd;
                ch.glideRi[base + static_cast<size_t> (k)] = cs * sd + sn * cd;
            }
            rr = ch.glideRr[base];
            ri = ch.glideRi[base];
        }
        bank.rr[static_cast<size_t> (s)] = rr;
        bank.ri[static_cast<size_t> (s)] = ri;

        const int eb = pkBand[sj];
        // Spectral-gate gain for this slot: one-pole towards this frame's
        // strong/weak target. A birth starts at its own target (attacks are not faded in);
        // a tracked partial's gain is smeared over kGateSmearSeconds (a gated tone leaves a
        // window-related tail instead of a one-hop step). The gate multiplies the amplitude
        // target only: comp/envelope-lock see the pre-gate pkAmpRaw, so it is not re-boosted.
        float gateG = 1.0f;
        if (gateOn)
        {
            const float gt = pkGateTarget[sj];
            float& gg = ch.gateGain[static_cast<size_t> (s)];
            gg = born ? gt : gg + gateSmooth * (gt - gg);
            gateG = gg;
        }
        // Spectral comb gain: a smooth notch pattern in log-frequency. Applied to the
        // amplitude TARGET only (not pkAmp/ePart), so the step-5 compensation and the envelope
        // lock keep referencing the un-combed amplitudes and cannot undo the notches; the
        // rendered bank amplitude (and takeSpectrumView) therefore shows them directly.
        float combG = 1.0f;
        if (combOn)
        {
            const float log2f = fastLog (std::max (rotEff[sj], 1.0f) * combInvRef) * kLog2e;
            float th = kTwoPi * (combNotches * log2f) + combPhase;
            th -= kTwoPi * std::floor (th * (1.0f / kTwoPi));   // [0, 2pi) for fastSinCos
            float sn, cs;
            fastSinCos (th, sn, cs);
            combG = 1.0f - combDepth * 0.5f * (1.0f - cs);
        }
        const float target = pkAmp[sj] * (pkLow[sj] ? 1.0f : ch.comp)
                             * (eb >= 0 ? envGain[static_cast<size_t> (eb)] : 1.0f) * gateG * combG;

        // Amplitude ramp. Attacks always reach the target within the hop (a linear ramp, as in v4).
        // Decays (target < current) follow an exponential release when release > 0, so a hard-gated
        // tone leaves a smooth, longer tail. release = 0 is the exact linear ramp (v4 behaviour).
        // The decay itself is stored (relTarget/relTauHops) and advanced one output hop at a time
        // by applyReleaseStage after the frame hold, so a hold division cannot stretch it; the
        // tick only freezes the target it moves toward.
        const float ampStart = amp[s];
        float ampEnd = target;
        if (target < ampStart && p.release > 0.0f)
        {
            // Pluck shapes an existing release by the partial's RANK h = j (the peak list is
            // ascending in frequency). 1/h shortens the high partials' tau (they die
            // first); Linear lengthens it (highs ring). The same shape is applied to the dying
            // tail when the peak disappears (step 7), so a partial's death continues the
            // decay it was already following. pluckAmount == 0 keeps shape exactly 1.0.
            const float pluckShape = pluckRankShape (p, j);
            // The control maps exponentially to 0..kReleaseMaxSecs (1 s at the top).
            const float tau = releaseSeconds (p.release)
                              * static_cast<float> (fs) * pluckShape;   // samples
            ch.relActive[static_cast<size_t> (s)] = 1;
            ch.relTarget[static_cast<size_t> (s)] = target;
            ch.relTauHops[static_cast<size_t> (s)] = tau / static_cast<float> (hop);
            // The per-hop stage advances amp this hop; keep the tick's own ramp at zero so the
            // two do not both run. max(|ampStart|, |target|) is the same reference the old
            // in-tick ampEnd would have produced (ampEnd lies between the two).
            ampEnd = ampStart;
        }
        else
        {
            ch.relActive[static_cast<size_t> (s)] = 0;
        }
        step[s] = (ampEnd - ampStart) * invHop;

        // Slow-follow reference level for the dying cleanup (release > 0 only). It keeps the
        // level the partial had while alive, so the tail's -60 dB floor is measured from that
        // level rather than from the already release-lagged amplitude at the death hop. No
        // audio effect; release == 0 never writes it (the default path is untouched).
        if (p.release > 0.0f)
        {
            float& ref = ch.slotRefAmp[static_cast<size_t> (s)];
            ref = std::max (std::max (std::fabs (ampEnd), std::fabs (target)), ref * 0.995f);
        }

        // Phase decorrelation: per-hop phase jitter, drawn from THIS channel's own
        // seeded stream (so L and R diverge) and scaled by the depth. It is applied by rotating
        // the unit rotor state, which is phase-only: the state keeps unit magnitude, so the
        // partial amplitudes, the per-sample steps and the total energy are all unchanged.
        // The half-width is capped (kPhaseJitterRad) so coherent structures keep their level
        // inside the ~1 dB energy budget. Guarded so depth == 0 leaves it bit-identical.
        if (p.phaseDecorrelation > 0.0f)
        {
            const float depth = std::clamp (p.phaseDecorrelation, 0.0f, 1.0f);
            uint32_t& g = ch.phaseRng;
            g ^= g << 13;
            g ^= g >> 17;
            g ^= g << 5;
            const float phi = static_cast<float> (static_cast<int32_t> (g)) * (kPhaseJitterRad / 2147483648.0f) * depth;
            float sn, cs;
            fastSinCos (phi, sn, cs);
            const float zr0 = bank.zr[static_cast<size_t> (s)], zi0 = bank.zi[static_cast<size_t> (s)];
            bank.zr[static_cast<size_t> (s)] = zr0 * cs - zi0 * sn;
            bank.zi[static_cast<size_t> (s)] = zi0 * cs + zr0 * sn;
        }

        // The spectral comb is an AMPLITUDE gain applied to `target` above; no
        // per-hop rotor rotation remains (the old phase-sawtooth rotation was the ring-mod /
        // squarewave-phase artifact and shifted the partial frequency).
    }
}

} // namespace ss
