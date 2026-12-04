// ClosePair.cpp
// ----------------------------------------------------------------------------
// SpectralStretch engine: long-window close-pair resolver.
//
// The default Auto analysis frame (2048 @ 48 kHz, 23.4 Hz/bin, Hann main lobe ~94 Hz wide)
// cannot resolve two steady sines less than ~half a bin apart: 120 + 140 Hz becomes ONE
// local maximum whose measured amplitude and frequency beat at the 20 Hz difference, and
// 120 + 130 Hz a slower beat. The dedicated long window (0.17 s -> 5.86 Hz bins,
// shared FFT, once per kLowBandUpdateHops hops) DOES contain both lines. This module scans
// that long spectrum around every main-frame peak and, when it finds exactly two real
// lines where the main frame has exactly one local maximum, replaces the merged peak with
// two measured partials:
//   * frequencies: a two-line least-squares fit against the exact periodic-Hann response
//     W(d) (the same closed form as buildCalibration), refined over a small 2-D grid. This
//     resolves 10 Hz separations reliably even when the long-frame magnitude has one lobe.
//   * amplitudes: the fit's per-line amplitudes (each line carries its measured power, so
//     the pair carries the merged lobe's power; the sum is stable instead of beating).
//   * phases: a Goertzel projection of the long frame at each line, referenced to the long
//     frame centre and extrapolated to the main frame centre with the measured frequency
//     (the same convention as LowBand.cpp / refinePeaks: phase at index N/2).
//
// The pair is measured once per long-window update and HELD for the intervening hops (the
// split is re-applied every hop, so the reconstruction does not toggle at the update rate).
// A main-frame beat null with no peak still gets the two lines inserted, so the split is
// continuous. The window is past-only: a pair that stops is held until the long window
// clears (documented limitation; a fast-moving pair also merges for one window).
//
// Never invent a pair from noise: the trigger requires a strong absolute level, a high
// peak-to-median ratio for both lines, the two lobes' power share, two separated local
// maxima on the detection update, and a two-line fit that explains measurably more energy
// than the one-line fit. A single tone fits one line (the second amplitude stays near zero)
// and is rejected. Only the low-mid band is touched ([main low cut, 500 Hz]) and a main
// peak with another main peak within +-4 main bins is left alone (a resolved neighbour).
// ----------------------------------------------------------------------------

#include "SpectralEngine.h"
#include "ClosePairFit.h"

#include <algorithm>
#include <cmath>

namespace ss
{
// Builds the exact-Hann W table for this long-window size. Called from prepareLowBand();
// the table is empty (and the resolver inert) whenever the long path is disabled.
void SpectralEngine::prepareClosePairs()
{
    pairWRe.clear();
    pairWIm.clear();
    if (lowN <= 0) return;
    pairWHalf = static_cast<int> (std::lround (kClosePairWRangeBins / kClosePairWStepBins));
    pairWStepBins = kClosePairWStepBins;
    closefit::buildHannTable (pairWRe, pairWIm, lowN, pairWHalf, pairWStepBins);
}

// Measurement tick (same cadence as the sub-cut tracker): re-fit every held pair and detect
// new ones in the main peak list. `centerLow` is the long frame's centre; the measured pair
// phasors refer to it.
void SpectralEngine::measureClosePairs (Channel& ch, int np, double centerLow)
{
    const bool master = (nCh < 2) || (&ch == chan[0].get());
    if (lowN <= 0 || pairWRe.empty() || np <= 0)
    {
        ch.nPairs = 0;
        ch.nCand = 0;
        if (master) nSharedPairs = 0;
        return;
    }

    const float mainCut = static_cast<float> (kLo) * binHz;
    const float pairLo  = mainCut;
    const float pairHi  = std::min (kClosePairMaxHz, 0.49f * static_cast<float> (fs));
    const float binLow  = lowBinHz;
    const int   kFillHi = std::min (lowM - 1, static_cast<int> (std::ceil (pairHi / binLow)) + 2);
    const float nLow    = static_cast<float> (lowN);

    ClosePair next[kClosePairMax];
    int nn = 0;

    auto covered = [&] (float f)
    {
        for (int i = 0; i < nn; ++i)
            if (f >= next[i].hz[0] - kClosePairMatchPadBins * binHz
                && f <= next[i].hz[1] + kClosePairMatchPadBins * binHz)
                return true;
        return false;
    };

    // Raw two-line fit over the window implied by the seeds (no validity gates).
    auto rawFit = [&] (float seed0, float seed1, float fMain, closefit::Fit& fit,
                       bool fixed) -> bool
    {
        const float lo = std::min (seed0, seed1), hi = std::max (seed0, seed1);
        int klo = static_cast<int> (std::floor ((lo - 2.0f * binHz) / binLow)) - 1;
        int khi = static_cast<int> (std::ceil ((hi + 2.0f * binHz) / binLow)) + 1;
        klo = std::clamp (klo, 1, kFillHi - 4);
        khi = std::clamp (khi, klo + 4, kFillHi);
        return closefit::twoLineFit (pairWRe, pairWIm, pairWHalf, pairWStepBins, binLow,
                                     lowRe, lowIm, klo, khi,
                                     kClosePairMinSepLowBins * binLow, seed0, seed1, fMain, fit,
                                     fixed);
    };

    // Fit + validate one pair. `fMain` is the main-frame peak it belongs to.
    auto tryFit = [&] (float seed0, float seed1, float fMain, closefit::Fit& fit,
                       bool fixed = false) -> bool
    {
        if (! rawFit (seed0, seed1, fMain, fit, fixed)) return false;

        // Both lines must be real and audible, distinct, and the second line must explain a
        // measurable part of the window energy (a single tone's lobe fits one line exactly).
        if (! (fit.q > 0.0) || ! (fit.q1 > 0.0)) return false;
        if (! (fit.q >= fit.q1 * static_cast<double> (kClosePairFitGain))) return false;
        if (! (fit.total > 0.0) || fit.q < kClosePairEnergyFrac * fit.total) return false;
        if (fit.amp[0] < kClosePairMinAmp || fit.amp[1] < kClosePairMinAmp) return false;
        const float sep = fit.hz[1] - fit.hz[0];
        if (! (sep >= kClosePairMinSepLowBins * binLow)) return false;
        if (sep > kClosePairMaxSepBins * binHz) return false;
        if (fit.hz[0] < pairLo || fit.hz[1] > pairHi) return false;
        if (std::fabs (fit.hz[0] - fMain) > (kClosePairSpanBins + 0.5f) * binHz) return false;
        if (std::fabs (fit.hz[1] - fMain) > (kClosePairSpanBins + 0.5f) * binHz) return false;
        return true;
    };

    auto makePair = [&] (const closefit::Fit& fit) -> ClosePair
    {
        ClosePair p;
        for (int i = 0; i < 2; ++i)
        {
            p.hz[i] = fit.hz[i];
            p.amp[i] = fit.amp[i];
            // The fit's complex amplitude is (A/2) e^{i phi0} with phi0 at the frame's first
            // sample; reference it to the centre (index N/2) like refinePeaks().
            const float phiC = fit.ph[i] + static_cast<float> (kPiDouble)
                               * fit.hz[i] * static_cast<float> (lowN) / static_cast<float> (fs);
            fastSinCos (phiC, p.ci[i], p.cr[i]);
        }
        p.center = centerLow;
        p.miss = 0;
        return p;
    };

    // ---- 0. stereo coherence: only the first channel decides WHERE to split -----------------
    // The channels are analysed in order, so channel 0 is the master (both at unit speed and on
    // the two-pass speed path). A follower adopts the master's exact frequency pair (its own long
    // spectrum supplies the channel's amplitudes and phases), so one channel can never split a
    // pair the other leaves merged.
    if (! master)
    {
        ch.nPairs = 0;
        ch.nCand = 0;
        const bool coherent = lrCorrelation() > 0.5f;   // shared input content (a real image)
        for (int i = 0; i < nSharedPairs && ch.nPairs < kClosePairMax; ++i)
        {
            const ClosePair& sp = sharedPairs[i];
            const float mid = 0.5f * (sp.hz[0] + sp.hz[1]);
            closefit::Fit fit;
            const bool ok = rawFit (sp.hz[0], sp.hz[1], mid, fit, true);
            if (coherent)
            {
                // The master decided the split; this channel MUST follow so the L/R partial
                // sets stay paired. Take this channel's own amplitudes/phases; if the fit is
                // degenerate, keep the master's amplitudes rather than dropping the split.
                ClosePair p;
                if (ok)
                {
                    fit.hz[0] = sp.hz[0];
                    fit.hz[1] = sp.hz[1];
                    p = makePair (fit);
                }
                else
                {
                    p = sp;
                    for (int k = 0; k < 2; ++k)
                        closefit::linePhase (lowFrame, sp.hz[k], fs, lowN, p.cr[k], p.ci[k]);
                    p.center = centerLow;
                    p.miss = 0;
                }
                ch.pairs[ch.nPairs++] = p;
            }
            else if (ok && tryFit (sp.hz[0], sp.hz[1], mid, fit, true))
            {
                // Decorrelated channels: only split where this channel's own content agrees.
                fit.hz[0] = sp.hz[0];
                fit.hz[1] = sp.hz[1];
                ch.pairs[ch.nPairs++] = makePair (fit);
            }
        }
        return;
    }

    // ---- 1. held pairs: re-fit against their main-frame peak -------------------------------
    for (int i = 0; i < ch.nPairs && nn < kClosePairMax; ++i)
    {
        const ClosePair& old = ch.pairs[i];
        const float lo = old.hz[0] - kClosePairMatchPadBins * binHz;
        const float hi = old.hz[1] + kClosePairMatchPadBins * binHz;
        int matches = 0;
        for (int q = 0; q < np; ++q)
        {
            const float f = pkFreq[static_cast<size_t> (q)];
            if (f >= lo && f <= hi && pkLow[static_cast<size_t> (q)] == 0) ++matches;
        }
        // Re-fit from the long window even through a main-frame beat null (0 or 2 lobes):
        // the long spectrum still holds both steady lines, and the fit's own gates decide.
        int fMainIdx = -1;
        float fMainD = 1.0e30f;
        const float mid = 0.5f * (old.hz[0] + old.hz[1]);
        for (int q = 0; q < np; ++q)
        {
            const float d = std::fabs (pkFreq[static_cast<size_t> (q)] - mid);
            if (d < fMainD) { fMainD = d; fMainIdx = q; }
        }
        const float fMain = fMainIdx >= 0 ? pkFreq[static_cast<size_t> (fMainIdx)] : mid;
        closefit::Fit fit;
        const bool ok = matches <= 2 && tryFit (old.hz[0], old.hz[1], fMain, fit);
        if (ok) next[nn++] = makePair (fit);
        else if (old.miss + 1 <= kClosePairHoldUpdates)
        {
            ClosePair held = old;
            ++held.miss;
            next[nn++] = held;
        }
    }

    // ---- 2. new detections: two long-frame lines around one main-frame peak ----------------
    // A birth needs the SAME pair on two consecutive updates. A single frequency-modulated
    // line (a vibrato/sweep inside one main lobe) can fit two lines once but its fitted
    // frequencies move by more than kClosePairConfirmHz in one update, so it is never split.
    ClosePair fresh[kClosePairMax];
    bool candUsed[kClosePairMax] = { false, false, false, false };
    int nf = 0;
    int tries = 0;
    for (int j = 0; j < np && nn < kClosePairMax && tries < 2 * kClosePairMax; ++j)
    {
        const size_t sj = static_cast<size_t> (j);
        const float f = pkFreq[sj];
        if (f < pairLo || f > pairHi) continue;
        if (covered (f)) continue;
        if (pkLow[sj] != 0 || pkGhost[sj] != 0) continue;
        if (pkAmpRaw[sj] < kClosePairMinAmp) continue;

        // Exactly one main-frame local maximum here: a resolved neighbour is left untouched.
        int near = 0;
        for (int q = 0; q < np; ++q)
            if (std::fabs (pkFreq[static_cast<size_t> (q)] - f) <= kClosePairSpanBins * binHz) ++near;
        if (near != 1) continue;

        // Two long-frame local maxima inside the same main-frame window.
        const int kc = static_cast<int> (std::lround (f / binLow));
        const int half = static_cast<int> (std::ceil (kClosePairSpanBins * binHz / binLow));
        const int a = std::max (1, kc - half);
        const int b = std::min (kFillHi - 1, kc + half);
        int k1 = -1, k2 = -1;
        float p1 = 0.0f, p2 = 0.0f;
        for (int k = a; k <= b; ++k)
        {
            const float v = lowMag2[static_cast<size_t> (k)];
            if (v > lowMag2[static_cast<size_t> (k - 1)] && v >= lowMag2[static_cast<size_t> (k + 1)])
            {
                if (v > p1) { p2 = p1; k2 = k1; p1 = v; k1 = k; }
                else if (v > p2) { p2 = v; k2 = k; }
            }
        }
        if (k2 < 0) continue;
        if (k1 > k2) { std::swap (k1, k2); std::swap (p1, p2); }
        if (k2 - k1 < 2) continue;   // no dip: not two distinct lines

        const float amp1 = std::sqrt (p1) * 4.0f / nLow;
        const float amp2 = std::sqrt (p2) * 4.0f / nLow;
        if (amp1 < kClosePairMinAmp || amp2 < kClosePairMinAmp) continue;

        // Peak-to-median tonality and pair power share over the fit window.
        const float s0 = static_cast<float> (k1) * binLow, s1 = static_cast<float> (k2) * binLow;
        int klo = static_cast<int> (std::floor ((s0 - 2.0f * binHz) / binLow)) - 1;
        int khi = static_cast<int> (std::ceil ((s1 + 2.0f * binHz) / binLow)) + 1;
        klo = std::clamp (klo, 1, kFillHi - 4);
        khi = std::clamp (khi, klo + 4, kFillHi);
        float band[160];
        int nb = 0;
        float totalP = 0.0f, pairP = 0.0f;
        for (int k = klo; k <= khi; ++k)
        {
            const float v = lowMag2[static_cast<size_t> (k)];
            totalP += v;
            if (std::abs (k - k1) <= 2 || std::abs (k - k2) <= 2) pairP += v;
            else if (nb < 160) band[nb++] = v;
        }
        if (nb == 0 || ! (totalP > 0.0f)) continue;
        if (pairP < kClosePairPurity * totalP) continue;
        std::nth_element (band, band + nb / 2, band + nb);
        const float median = band[nb / 2];
        if (! (p1 >= kLowBandPeakToMedian * median && p2 >= kLowBandPeakToMedian * median)) continue;

        // Parabolic seeds (the fit refines them; the calibration table is built for the main
        // N and its map is N-independent to well below the fit's resolution).
        auto seedOf = [&] (int k) -> float
        {
            const float l0 = fastLog (lowMag2[static_cast<size_t> (k - 1)] + 1.0e-30f);
            const float l1 = fastLog (lowMag2[static_cast<size_t> (k)] + 1.0e-30f);
            const float l2 = fastLog (lowMag2[static_cast<size_t> (k + 1)] + 1.0e-30f);
            const float den = l0 - 2.0f * l1 + l2;
            float d = 0.0f;
            if (den < -1.0e-6f) d = std::clamp (0.5f * (l0 - l2) / den, -0.5f, 0.5f);
            return (static_cast<float> (k) + d) * binLow;
        };
        closefit::Fit fit;
        ++tries;
        if (! tryFit (seedOf (k1), seedOf (k2), f, fit)) continue;
        const ClosePair cand = makePair (fit);

        int cm = -1;
        for (int c = 0; c < ch.nCand; ++c)
        {
            if (candUsed[c]) continue;
            const ClosePair& pv = ch.cand[c];
            if (std::fabs (cand.hz[0] - pv.hz[0]) > kClosePairConfirmHz) continue;
            if (std::fabs (cand.hz[1] - pv.hz[1]) > kClosePairConfirmHz) continue;
            const float r0 = cand.amp[0] / std::max (pv.amp[0], 1.0e-12f);
            const float r1 = cand.amp[1] / std::max (pv.amp[1], 1.0e-12f);
            if (r0 < 1.0f / kClosePairConfirmAmp || r0 > kClosePairConfirmAmp) continue;
            if (r1 < 1.0f / kClosePairConfirmAmp || r1 > kClosePairConfirmAmp) continue;
            cm = c;
            break;
        }
        if (cm >= 0)
        {
            candUsed[cm] = true;       // confirmed: two consecutive updates agree
            next[nn++] = cand;
        }
        else if (nf < kClosePairMax)
            fresh[nf++] = cand;
    }

    for (int i = 0; i < nn; ++i) ch.pairs[i] = next[i];
    ch.nPairs = nn;
    for (int i = 0; i < nf; ++i) ch.cand[i] = fresh[i];
    ch.nCand = nf;

    // Publish the master's confirmed set for the follower channel(s) of this hop.
    for (int i = 0; i < nn; ++i) sharedPairs[i] = ch.pairs[i];
    nSharedPairs = nn;
}

// Every hop: split the held pairs out of the main peak list. A matched merged peak is
// replaced by its two lines; when the main frame has no peak (a beat null) the two lines are
// inserted at their sorted position so the split is continuous.
int SpectralEngine::applyClosePairs (Channel& ch, int np, float& ePart, double center)
{
    if (lowN <= 0 || ch.nPairs <= 0) return np;

    const int capacity = std::min (bankSize, static_cast<int> (pkFreq.size()));
    float used[kClosePairMax * 2];
    int nUsed = 0;
    auto copyPeak = [&] (int dst, int src)
    {
        const size_t d = static_cast<size_t> (dst), s = static_cast<size_t> (src);
        pkFreq[d] = pkFreq[s]; pkAmp[d] = pkAmp[s]; pkAmpRaw[d] = pkAmpRaw[s];
        pkAmpMeas[d] = pkAmpMeas[s]; pkCr[d] = pkCr[s]; pkCi[d] = pkCi[s];
        pkBin[d] = pkBin[s]; pkBand[d] = pkBand[s]; pkGateTarget[d] = pkGateTarget[s];
        pkMag[d] = pkMag[s]; pkScore[d] = pkScore[s]; pkGhost[d] = pkGhost[s];
        pkLow[d] = pkLow[s]; pkBorn[d] = pkBorn[s]; pkSlot[d] = pkSlot[s];
    };

    for (int pi = 0; pi < ch.nPairs; ++pi)
    {
        const ClosePair& p = ch.pairs[pi];
        const float f0 = p.hz[0], f1 = p.hz[1];
        const float lo = f0 - kClosePairMatchPadBins * binHz;
        const float hi = f1 + kClosePairMatchPadBins * binHz;

        auto alreadySplit = [&] (float f)
        {
            for (int u = 0; u < nUsed; ++u)
                if (std::fabs (used[static_cast<size_t> (u)] - f) < 0.25f * binHz) return true;
            return false;
        };

        int mIdx[2] = { -1, -1 };
        int matches = 0;
        for (int q = 0; q < np; ++q)
        {
            const float f = pkFreq[static_cast<size_t> (q)];
            if (f >= lo && f <= hi && pkLow[static_cast<size_t> (q)] == 0 && ! alreadySplit (f))
            {
                if (matches < 2) mIdx[matches] = q;
                ++matches;
            }
        }
        // 0 = the main frame shows a beat null (insert both lines), 1 = the usual merged
        // peak, 2 = the main frame resolved two lobes of the same pair at a null (replace
        // both). Anything more means a real neighbour moved in: leave it merged.
        if (matches > 2) continue;
        const int removed = matches;
        const int need = 2 - removed;                       // net peak-count change
        if (np + need > capacity) continue;

        int pos = 0;
        if (removed > 0) pos = mIdx[0];
        else
            while (pos < np && pkFreq[static_cast<size_t> (pos)] < f0) ++pos;

        // Carry the user's step-4 shaping gain (tilt/limiter/formant/blur) from the merged
        // peak; exactly 1 at the defaults. Use the matched peak closest to the pair centre.
        float gain = 1.0f;
        int band = -1;
        const float mid = 0.5f * (f0 + f1);
        int pick = -1;
        float pickD = 1.0e30f;
        for (int q = 0; q < removed; ++q)
        {
            const float d = std::fabs (pkFreq[static_cast<size_t> (mIdx[q])] - mid);
            if (d < pickD) { pickD = d; pick = mIdx[q]; }
        }
        float removedEnergy = 0.0f;
        for (int q = 0; q < removed; ++q)
        {
            const float a = pkAmpRaw[static_cast<size_t> (mIdx[q])];
            removedEnergy += 0.5f * a * a;
        }
        if (pick >= 0)
        {
            band = pkBand[static_cast<size_t> (pick)];
            const float raw = pkAmpRaw[static_cast<size_t> (pick)];
            if (raw > 1.0e-20f)
            {
                gain = pkAmp[static_cast<size_t> (pick)] / raw;
                if (! (gain > 0.0f) || ! std::isfinite (gain)) gain = 1.0f;
            }
        }

        // Extrapolate the two measured phasors from the long centre to this main centre.
        float cr[2], ci[2];
        for (int i = 0; i < 2; ++i)
        {
            const double dt = center - p.center;
            float s, c;
            fastSinCos (static_cast<float> (kTwoPi * static_cast<double> (p.hz[i]) * dt / fs), s, c);
            float rr = p.cr[i] * c - p.ci[i] * s;
            float ri = p.cr[i] * s + p.ci[i] * c;
            const float nrm = 1.0f / std::sqrt (rr * rr + ri * ri + 1.0e-30f);
            cr[i] = rr * nrm;
            ci[i] = ri * nrm;
        }

        // Make room / close the gap. Both inserted lines land at `pos` (ascending), which is
        // the matched peak (or the sorted insert point), so the list stays ascending.
        if (need > 0)
            for (int q = np - 1; q >= pos + removed; --q) copyPeak (q + need, q);
        else if (need < 0)
            for (int q = pos + removed; q < np; ++q) copyPeak (q + need, q);

        for (int i = 0; i < 2; ++i)
        {
            const int d = pos + i;
            const size_t sd = static_cast<size_t> (d);
            pkFreq[sd] = p.hz[i];
            pkAmpRaw[sd] = p.amp[i];
            pkAmp[sd] = p.amp[i] * gain;
            pkAmpMeas[sd] = p.amp[i];
            pkCr[sd] = cr[i];
            pkCi[sd] = ci[i];
            pkBin[sd] = std::clamp (static_cast<int> (std::lround (p.hz[i] / binHz)), 0, M);
            pkBand[sd] = band;
            pkGateTarget[sd] = 1.0f;
            pkMag[sd] = 0.0f;
            pkScore[sd] = 0.0f;
            pkGhost[sd] = 0;
            pkLow[sd] = 0;
            pkBorn[sd] = 0;
            pkSlot[sd] = -1;
            if (nUsed < kClosePairMax * 2) used[nUsed++] = p.hz[i];
        }

        // Step-5 compensation reference for the pair. ePart must be the MODEL's frame
        // energy, not just the sum of the two individual powers: a close pair's two sines
        // interfere inside the main window, and eFrame (the source frame energy) contains
        // that cross term. Leaving it out makes comp follow the interference and re-create
        // a 1-2 dB, 20 Hz amplitude ripple (AM sidebands at |f1+f2|/|f1-f2|). The exact
        // windowed cross term is added here, with the w^2 Hann transform and the measured
        // relative phase at the main frame centre.
        float pairEnergy = 0.5f * (p.amp[0] * p.amp[0] + p.amp[1] * p.amp[1]);
        // Windowed cross term at this centre: e^{i(dphi - pi d)} W2(d), d in main bins.
        const double d = static_cast<double> (p.hz[1] - p.hz[0]) / static_cast<double> (binHz);
        double w2r = 0.0, w2i = 0.0;
        closefit::hannW2 (d, static_cast<double> (N), w2r, w2i);
        // e^{i dphi} = (cr1 + i ci1)(cr0 - i ci0)
        double er = static_cast<double> (cr[1] * cr[0] + ci[1] * ci[0]);
        double ei = static_cast<double> (ci[1] * cr[0] - cr[1] * ci[0]);
        double rotR = std::cos (-kPiDouble * d), rotI = std::sin (-kPiDouble * d);
        const double er2 = er * rotR - ei * rotI;
        const double ei2 = er * rotI + ei * rotR;
        const double reW = er2 * w2r - ei2 * w2i;
        const float interf = static_cast<float> (
            (8.0 * static_cast<double> (p.amp[0]) * static_cast<double> (p.amp[1])
             / (3.0 * static_cast<double> (N))) * reW);
        ePart = std::max (0.0f, ePart - removedEnergy + pairEnergy + interf);
        np += need;
    }
    return np;
}

} // namespace ss

