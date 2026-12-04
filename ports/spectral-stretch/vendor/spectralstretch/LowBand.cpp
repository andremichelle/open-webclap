// LowBand.cpp
// ----------------------------------------------------------------------------
// SpectralStretch engine: the dedicated sub-cut low-band tracker.
//
// The main analyser's peak scan starts at kLo = ceil(5 Hz / binHz). At the Auto FFT
// (2048 @ 48 kHz, 23.4 Hz/bin) every partial below ~23 Hz lies inside the DC bin, and the
// 42.6 ms frame covers less than half a cycle of a 10 Hz tone: its amplitude and phase are
// not separable from DC within that window. This module analyses a longer PAST-only window
// (kLowBandWindowSeconds, ~0.17 s) that resolves 10 Hz, detects one strong stable line below
// the main low cut, and carries it into the ordinary peak list as a measured partial. The
// rest of the pipeline (tracking, amplitude ramps, rotor, spectrograph identity) is unchanged.
//
// It is active only when the main low cut is above ~8 Hz (small N / Auto); at larger FFTs the
// lowered main cut already reaches the band and the path is an exact no-op. A line is only
// injected after kLowBandStableUpdates consecutive detections at the same frequency, with an
// absolute level and a band-purity/peak-to-median gate, so noise/click low-band content is
// never turned into a tone. The window is past-only because the main frame has only M samples
// of future available; its long-window phase is extrapolated to the main frame centre with the
// measured frequency. A steady low tone is reconstructed; a fast low transient is not
// (documented limitation).
//
// The measurement runs at every speed, independent of the stereo path. Each channel measures
// its own presence, frequency, level and phase, so a line only one channel carries stays in
// that channel and is never invented in the other. When the rotors free-run (speed != 1) a
// follower adopts the master's FREQUENCY (within kLowBandSharedHz) for a shared line; amplitude
// and phase stay each channel's own. At unit speed each channel renders its own measurement and
// the step-8 phase lock holds the image.
//
// When the step-8 phase lock is released (speed != 1) the rotors free-run, so the short
// frame's noisy frequency estimate of a line in the low bass band above the cut would step
// the rendered pitch on every hop. There the long-window measurement supplies that peak's
// FREQUENCY at the long-update cadence (its presence, amplitude and phase stay the main
// scan's): the near-cut case adds no partial and removes none. The measurement covers the
// first few bins above the cut (the bass fundamentals the short frame cannot resolve) and is
// only applied when the main scan has a single line in that band, so a resolved pair is not
// overwritten. The sub-cut line below the cut is unchanged.
// ----------------------------------------------------------------------------

#include "SpectralEngine.h"

#include <algorithm>
#include <cmath>

namespace ss
{

// Builds the optional sub-cut analyser. Called from allocate(), so it is rebuilt with the
// FFT size / sample rate and freed with the rest of the N-dependent state.
void SpectralEngine::prepareLowBand()
{
    lowN = 0;
    // Keep the sub-cut update cadence at the SAME wall-clock time across hop divisors:
    // at the default 32 the cadence is the historical 16 hops (bit-identical); Fine doubles the
    // hop rate so it updates every 8 hops, Coarse halves it so it updates every 32 hops.
    lowUpdateHops = std::max (1, static_cast<int> (std::lround (
        static_cast<double> (kLowBandUpdateHops) * static_cast<double> (kHopDivisor)
        / static_cast<double> (std::max (1, hopDivisor)))));
    const float mainCut = static_cast<float> (kLo) * binHz;
    if (! (mainCut > 8.0f)) return;   // large FFT: the lowered main cut already reaches the band

    const int target = static_cast<int> (std::lround (fs * static_cast<double> (kLowBandWindowSeconds)));
    int order = 10;                   // 1024
    while (order < 17 && (1 << order) < target) ++order;
    lowN = 1 << order;
    if (lowN <= N) return;            // no resolution gain (cannot happen with mainCut > 8 Hz)

    lowM = lowN / 2;
    lowBinHz = static_cast<float> (fs / static_cast<double> (lowN));
    lowFft.init (order);

    lowWin.resize (static_cast<size_t> (lowN));
    for (int i = 0; i < lowN; ++i)
        lowWin[static_cast<size_t> (i)] = 0.5f * (1.0f - std::cos (kTwoPi * static_cast<float> (i)
                                                                  / static_cast<float> (lowN)));

    lowFrame.assign (static_cast<size_t> (lowN + 8), 0.0f);
    lowTmp.assign (static_cast<size_t> (lowN + 8), 0.0f);
    lowRe.assign (static_cast<size_t> (lowM + 2), 0.0f);
    lowIm.assign (static_cast<size_t> (lowM + 2), 0.0f);
    lowMag2.assign (static_cast<size_t> (lowM + 2), 0.0f);

    lowKLo = std::clamp (static_cast<int> (std::ceil (5.0 / static_cast<double> (lowBinHz))), 1, lowM - 2);
    lowKHi = std::clamp (static_cast<int> (std::ceil (static_cast<double> (mainCut) / lowBinHz)),
                         lowKLo + 1, lowM - 2);
    if (lowKHi - lowKLo < 1) lowN = 0;
    // the close-pair resolver shares this long FFT/window; build its W table.
    prepareClosePairs();
}

// Local copy of loadFrameN's interpolation for the longer low window: loadFrameN's scratch
// (`tmp`) is sized for the main N, and the low window is deliberately longer.
int SpectralEngine::appendLowPeak (Channel& ch, int np, float& ePart, double center, const Params& p,
                                   bool allowClosePairs, bool stabiliseNearCut)
{
    if (lowN <= 0) return np;
    if (! allowClosePairs) { ch.nPairs = 0; ch.nCand = 0; nSharedPairs = 0; }
    // pkLow is only written by this method; clear the previous hop's flags before any main
    // peak can inherit one from a shifted slot.
    for (int j = 0; j < np; ++j) pkLow[static_cast<size_t> (j)] = 0;

    const float mainCut = static_cast<float> (kLo) * binHz;
    const bool master = (nCh < 2) || (&ch == chan[0].get());
    // The follower frequency adoption is needed when the rotors free-run (the step-8 phase
    // lock is released); at unit speed each channel's own measurement is rendered and the
    // lock already holds the image, so the unit-speed render stays exactly as it was.
    const bool freeRun = std::fabs (std::fabs (effSpeed) - 1.0) > 1.0e-9;

    // ---- 1. measure (once every lowUpdateHops hops; scaled with the hop) --------
    if ((ch.lowTick++ % std::max (1, lowUpdateHops)) == 0)
    {
        // The master republishes this update; a follower must never adopt an older line.
        if (master) sharedLowValid = false;
        const double centerLow = center + 0.5 * static_cast<double> (N - lowN);
        const double startLow = centerLow - 0.5 * static_cast<double> (lowN);
        if (startLow >= 0.0)
        {
            const double base = std::floor (centerLow);
            const float frac = static_cast<float> (centerLow - base);
            const int64_t i0 = static_cast<int64_t> (base) - lowN / 2;
            copyRange (ch, i0 - 1, lowN + 3, lowTmp.data());
            const float* t = lowTmp.data();
            if (p.interpolation == Interp::off || frac < 1.0e-6f)
                for (int i = 0; i < lowN; ++i) lowFrame[static_cast<size_t> (i)] = t[i + 1] * lowWin[static_cast<size_t> (i)];
            else if (p.interpolation == Interp::linear)
                for (int i = 0; i < lowN; ++i)
                    lowFrame[static_cast<size_t> (i)] = (t[i] * (1.0f - frac) + t[i + 1] * frac) * lowWin[static_cast<size_t> (i)];
            else
            {
                const float t2 = frac * frac, t3 = t2 * frac;
                const float c0 = -0.5f * t3 + t2 - 0.5f * frac;
                const float c1 = 1.5f * t3 - 2.5f * t2 + 1.0f;
                const float c2 = -1.5f * t3 + 2.0f * t2 + 0.5f * frac;
                const float c3 = 0.5f * t3 - 0.5f * t2;
                for (int i = 0; i < lowN; ++i)
                    lowFrame[static_cast<size_t> (i)] = (c0 * t[i] + c1 * t[i + 1] + c2 * t[i + 2] + c3 * t[i + 3])
                                                        * lowWin[static_cast<size_t> (i)];
            }

            lowFft.forward (lowFrame.data(), lowRe.data(), lowIm.data());
            // Search a little ABOVE the main cut as well: the strongest low-band line tells us
            // whether the energy is a real sub-cut tone or the window lobe of a main partial
            // that the main scan already tracks (e.g. 25 Hz at Auto leaks to ~21 Hz). The same
            // measurement supplies the stable frequency of a near-cut line (speed path).
            const int searchHi = std::min (lowM - 2, static_cast<int> (std::ceil (
                (static_cast<double> (mainCut) + 4.0 * lowBinHz) / lowBinHz)));
            float sumP = 0.0f;
            const int fillLo = std::max (0, lowKLo - 1);
            // also fill the close-pair band once per update (the same FFT feeds both).
            const int pairFillHi = std::min (lowM - 1, static_cast<int> (std::ceil (
                std::min (kClosePairMaxHz, 0.49f * static_cast<float> (fs)) / lowBinHz)) + 2);
            const int fillHi = std::max (searchHi + 1, pairFillHi);
            for (int k = fillLo; k <= fillHi; ++k)
            {
                const float pr = lowRe[static_cast<size_t> (k)], pi = lowIm[static_cast<size_t> (k)];
                lowMag2[static_cast<size_t> (k)] = pr * pr + pi * pi;
                if (k >= lowKLo && k <= searchHi) sumP += lowMag2[static_cast<size_t> (k)];
            }

            // two-line close pairs in the same long spectrum
            if (allowClosePairs) measureClosePairs (ch, np, centerLow);

            int best = -1;
            float bestP = 0.0f;
            for (int k = lowKLo; k <= searchHi; ++k)
            {
                const float v = lowMag2[static_cast<size_t> (k)];
                if (v > lowMag2[static_cast<size_t> (k - 1)] && v >= lowMag2[static_cast<size_t> (k + 1)]
                    && v > bestP)
                {
                    best = k;
                    bestP = v;
                }
            }
            // Robust "tonal vs noise" floor: the median of the band OUTSIDE the peak's own
            // ±2-bin main lobe. A tone leaves near-zero bins there; broadband low-band noise
            // fills them, so the peak/floor ratio separates them by orders of magnitude.
            float bandFloor = 0.0f;
            if (best > 0)
            {
                float band[64];
                int nb = 0;
                for (int k = lowKLo; k <= searchHi && nb < 64; ++k)
                    if (k < best - 2 || k > best + 2) band[nb++] = lowMag2[static_cast<size_t> (k)];
                if (nb == 0)
                    for (int k = lowKLo; k <= searchHi && nb < 64; ++k) band[nb++] = lowMag2[static_cast<size_t> (k)];
                if (nb > 0)
                {
                    std::nth_element (band, band + nb / 2, band + nb);
                    bandFloor = band[nb / 2];
                }
            }

            float candHz = 0.0f, candAmp = 0.0f, candCr = 0.0f, candCi = 0.0f;
            if (best > 0 && sumP > 0.0f && bestP >= kLowBandPurity * sumP
                && bestP >= kLowBandPeakToMedian * bandFloor)
            {
                const float l0 = fastLog (lowMag2[static_cast<size_t> (best - 1)] + 1.0e-30f);
                const float l1 = fastLog (bestP + 1.0e-30f);
                const float l2 = fastLog (lowMag2[static_cast<size_t> (best + 1)] + 1.0e-30f);
                const float den = l0 - 2.0f * l1 + l2;
                float delta = 0.0f, gain = 1.0f;
                if (den < -1.0e-6f)
                {
                    const float pb = std::clamp (0.5f * (l0 - l2) / den, -0.5f, 0.5f);
                    const float pos = (pb + 0.5f) * static_cast<float> (kCalibPoints - 1);
                    const int i0c = std::min (static_cast<int> (pos), kCalibPoints - 2);
                    const float tt = pos - static_cast<float> (i0c);
                    delta = calibDelta[static_cast<size_t> (i0c)] * (1.0f - tt) + calibDelta[static_cast<size_t> (i0c + 1)] * tt;
                    gain = calibGain[static_cast<size_t> (i0c)] * (1.0f - tt) + calibGain[static_cast<size_t> (i0c + 1)] * tt;
                }
                candHz = (static_cast<float> (best) + delta) * lowBinHz;
                const float mag = std::sqrt (bestP);
                candAmp = mag * gain * (4.0f / static_cast<float> (lowN));
                candCr = lowRe[static_cast<size_t> (best)] / mag;
                candCi = lowIm[static_cast<size_t> (best)] / mag;
                if (best & 1) { candCr = -candCr; candCi = -candCi; }
            }

            // Sub-cut line: the strongest line is below the main cut. Its amplitude, phase and
            // frequency are held between updates (the existing sub-cut tracker).
            const bool foundSub = candHz < mainCut && candHz >= 5.0f && candAmp >= kLowBandMinAmp;
            if (foundSub)
            {
                // stability: the same frequency (within 0.6 Hz) and level (within ~3 dB) on
                // consecutive updates. Random low-band noise does not survive this.
                const bool same = ch.lowStable > 0
                    && std::fabs (candHz - ch.lowCandHz) < 0.6f
                    && candAmp > 0.5f * ch.lowCandAmp && candAmp < 2.0f * ch.lowCandAmp;
                ch.lowStable = same ? ch.lowStable + 1 : 1;
                ch.lowCandHz = candHz;
                ch.lowCandAmp = candAmp;
                ch.lowMiss = 0;
                if (ch.lowStable >= kLowBandStableUpdates)
                {
                    // A follower adopts the master's FREQUENCY only when both channels see the
                    // line at the same place; its own amplitude and phase stay this channel's.
                    // A line only one channel carries is left exactly where that channel has it.
                    // The adopted value is used as-is: the master has already smoothed it over
                    // updates, so smoothing it again on the follower would drift the two apart.
                    float renderHz = candHz;
                    bool adopted = false;
                    if (! master && freeRun && sharedLowValid
                        && std::fabs (candHz - sharedLowHz)
                           <= std::max (kLowBandSharedHz, 0.01f * candHz))
                    {
                        renderHz = sharedLowHz;
                        adopted = true;
                    }
                    ch.lowValid = true;
                    ch.lowHz = adopted ? renderHz
                                       : (ch.lowStable == kLowBandStableUpdates
                                              ? renderHz : 0.5f * (ch.lowHz + renderHz));
                    ch.lowAmp = ch.lowStable == kLowBandStableUpdates ? candAmp
                                                                      : 0.5f * (ch.lowAmp + candAmp);
                    ch.lowCr = candCr;
                    ch.lowCi = candCi;
                    ch.lowCenter = centerLow;
                }
            }
            else
            {
                ch.lowStable = 0;
                // Hold a confirmed line through a few missed updates (its phase keeps
                // free-running from the last measurement); drop it after ~4 update intervals.
                if (ch.lowValid && ++ch.lowMiss > 4) ch.lowValid = false;
            }
            // Publish the master's held line for the follower channel(s) of this same update.
            if (master)
            {
                sharedLowValid = ch.lowValid;
                sharedLowHz = ch.lowHz;
            }

            // Near-cut line (first main bin above the cut): only its FREQUENCY is taken from
            // the long window. The short frame cannot resolve this bin, so at speed != 1 its
            // per-hop estimate would step the free-running rotor; the stable long-window
            // frequency is held between updates instead. Presence, amplitude and phase stay
            // the main scan's (nothing is injected or removed). The diagnostic extra-bin
            // variant widens the band to the strongest tonal line in the first few bins
            // above the cut, to test whether the whole bass band is the unstable one.
            if (stabiliseNearCut)
            {
                auto noteNearCut = [&] (bool found, float hz, float amp)
                {
                    if (found)
                    {
                        const bool same = ch.nearStable > 0
                            && std::fabs (hz - ch.nearCandHz) < 0.6f
                            && amp > 0.5f * ch.nearCandAmp && amp < 2.0f * ch.nearCandAmp;
                        ch.nearStable = same ? ch.nearStable + 1 : 1;
                        ch.nearCandHz = hz;
                        ch.nearCandAmp = amp;
                        ch.nearMiss = 0;
                        if (ch.nearStable >= kLowBandStableUpdates)
                        {
                            ch.nearValid = true;
                            ch.nearHz = ch.nearStable == kLowBandStableUpdates ? hz
                                                                              : 0.5f * (ch.nearHz + hz);
                        }
                    }
                    else
                    {
                        ch.nearStable = 0;
                        if (ch.nearValid && ++ch.nearMiss > 4) ch.nearValid = false;
                    }
                };

                // The stable line is measured over the first few main bins above the cut, not
                // just the first one. The short frame cannot resolve the bass fundamentals
                // living there (one bin is 23 Hz at Auto), so at a released phase lock their
                // per-hop frequency estimate steps the free-running rotor on every kick/snare;
                // the long window resolves them and its value is held between updates. The
                // band only widens the MEASUREMENT: the replacement below still requires that
                // the main scan has exactly one line in the band, so a resolved pair or a
                // transient is never overwritten.
                const int nearExtraBins = std::max (2, diagNearCutExtraBins);
                const int nearHi = std::min (lowM - 2, static_cast<int> (std::ceil (
                    (static_cast<double> (mainCut)
                     + static_cast<double> (1 + nearExtraBins) * binHz) / lowBinHz)));
                int nb = -1;
                float nbP = 0.0f;
                for (int k = std::max (1, lowKLo); k <= nearHi; ++k)
                {
                    const float v = lowMag2[static_cast<size_t> (k)];
                    if (v > lowMag2[static_cast<size_t> (k - 1)]
                        && v >= lowMag2[static_cast<size_t> (k + 1)] && v > nbP)
                    {
                        nb = k;
                        nbP = v;
                    }
                }
                float nHz = 0.0f, nAmp = 0.0f;
                if (nb > 0)
                {
                    // Tonal gate only: the widened band can hold several harmonics, so the
                    // single-line purity share the sub-cut path uses would reject it.
                    float band[64];
                    int nfl = 0;
                    for (int k = lowKLo; k <= nearHi && nfl < 64; ++k)
                        if (k < nb - 2 || k > nb + 2) band[nfl++] = lowMag2[static_cast<size_t> (k)];
                    float floorN = 0.0f;
                    if (nfl > 0)
                    {
                        std::nth_element (band, band + nfl / 2, band + nfl);
                        floorN = band[nfl / 2];
                    }
                    if (nbP >= kLowBandPeakToMedian * floorN)
                    {
                        const float l0 = fastLog (lowMag2[static_cast<size_t> (nb - 1)] + 1.0e-30f);
                        const float l1 = fastLog (nbP + 1.0e-30f);
                        const float l2 = fastLog (lowMag2[static_cast<size_t> (nb + 1)] + 1.0e-30f);
                        const float den = l0 - 2.0f * l1 + l2;
                        float delta = 0.0f, gain = 1.0f;
                        if (den < -1.0e-6f)
                        {
                            const float pb = std::clamp (0.5f * (l0 - l2) / den, -0.5f, 0.5f);
                            const float pos = (pb + 0.5f) * static_cast<float> (kCalibPoints - 1);
                            const int i0c = std::min (static_cast<int> (pos), kCalibPoints - 2);
                            const float tt = pos - static_cast<float> (i0c);
                            delta = calibDelta[static_cast<size_t> (i0c)] * (1.0f - tt)
                                  + calibDelta[static_cast<size_t> (i0c + 1)] * tt;
                            gain = calibGain[static_cast<size_t> (i0c)] * (1.0f - tt)
                                 + calibGain[static_cast<size_t> (i0c + 1)] * tt;
                        }
                        nHz = (static_cast<float> (nb) + delta) * lowBinHz;
                        nAmp = std::sqrt (nbP) * gain * (4.0f / static_cast<float> (lowN));
                    }
                }
                const bool foundNear = nHz >= mainCut
                    && nHz < mainCut + static_cast<float> (1 + nearExtraBins) * binHz
                    && nAmp >= kLowBandMinAmp;
                noteNearCut (foundNear, nHz, nAmp);
            }
        }
    }

    // ---- 2. replace the main scan's near-cut partials with the accurate line -------------
    // Apply the close-pair split every hop (the measurement is held between long
    // updates). This runs before the sub-cut removal/injection so both paths are independent.
    if (allowClosePairs) np = applyClosePairs (ch, np, ePart, center);

    // Near-cut line: the main scan's measured presence, amplitude and phase are kept; only
    // its noisy free-running frequency is replaced by the stable long-window value. Apply it
    // only when the main scan really has ONE line in the stabilised bass band: a resolved
    // pair (or a split pair) has two peaks there, and overwriting one of them with the merged
    // long-window estimate would move a main-tracked partial. A channel that does not carry
    // the peak is untouched (no line is invented or suppressed).
    if (stabiliseNearCut && ch.nearValid)
    {
        const int nearExtraBins = std::max (2, diagNearCutExtraBins);
        const float nearLo = mainCut;
        const float nearHi = mainCut + static_cast<float> (1 + nearExtraBins) * binHz;
        int nearCount = 0, best = -1;
        float bestD = 1.0f * binHz;
        for (int j = 0; j < np; ++j)
        {
            const size_t sj = static_cast<size_t> (j);
            if (pkLow[sj] != 0 || pkGhost[sj] != 0) continue;
            const float f = pkFreq[sj];
            if (f >= nearLo && f < nearHi) ++nearCount;
            const float d = std::fabs (f - ch.nearHz);
            if (d < bestD) { bestD = d; best = j; }
        }
        if (nearCount == 1 && best >= 0) pkFreq[static_cast<size_t> (best)] = ch.nearHz;
    }

    if (!ch.lowValid) return np;
    // The main scan can still report a peak in its first bin for a tone below the cut (e.g.
    // 20 Hz at Auto lands on bin 1). That estimate is amplitude/phase biased, and keeping it
    // alongside the long-window line doubles the tone (measured +2.4 dB). Drop every main
    // peak the long-window band covers once a line is confirmed; subtract its energy from the
    // step-5 reference so the other partials' compensation is not inflated by it.
    {
        int w = 0;
        for (int j = 0; j < np; ++j)
        {
            const float f = pkFreq[static_cast<size_t> (j)];
            if (f < mainCut && pkLow[static_cast<size_t> (j)] == 0 && pkGhost[static_cast<size_t> (j)] == 0)
            {
                ePart = std::max (0.0f, ePart - 0.5f * pkAmp[static_cast<size_t> (j)]
                                                         * pkAmp[static_cast<size_t> (j)]);
                continue;
            }
            if (w != j)
            {
                const size_t d = static_cast<size_t> (w), s = static_cast<size_t> (j);
                pkFreq[d] = pkFreq[s]; pkAmp[d] = pkAmp[s]; pkAmpRaw[d] = pkAmpRaw[s];
                pkAmpMeas[d] = pkAmpMeas[s]; pkCr[d] = pkCr[s]; pkCi[d] = pkCi[s];
                pkBin[d] = pkBin[s]; pkBand[d] = pkBand[s]; pkGateTarget[d] = pkGateTarget[s];
                pkMag[d] = pkMag[s]; pkScore[d] = pkScore[s]; pkGhost[d] = pkGhost[s];
                pkLow[d] = pkLow[s]; pkBorn[d] = pkBorn[s]; pkSlot[d] = pkSlot[s];
            }
            ++w;
        }
        np = w;
    }

    // ---- 3. inject the tracked line into this hop's peak list -----------------------------
    if (np >= bankSize || np + 1 > static_cast<int> (pkFreq.size())) return np;

    const int bin = std::clamp (static_cast<int> (std::lround (ch.lowHz / binHz)), 0, M);
    const double dt = center - ch.lowCenter;
    float sr, crr;
    fastSinCos (static_cast<float> (kTwoPi * static_cast<double> (ch.lowHz) * dt / fs), sr, crr);
    const float cr = ch.lowCr * crr - ch.lowCi * sr;
    const float ci = ch.lowCr * sr + ch.lowCi * crr;

    // The peak list is ascending in frequency and the low line is below every main peak.
    for (int j = np; j > 0; --j)
    {
        const size_t d = static_cast<size_t> (j), s = static_cast<size_t> (j - 1);
        pkFreq[d] = pkFreq[s]; pkAmp[d] = pkAmp[s]; pkAmpRaw[d] = pkAmpRaw[s];
        pkAmpMeas[d] = pkAmpMeas[s]; pkCr[d] = pkCr[s]; pkCi[d] = pkCi[s];
        pkBin[d] = pkBin[s]; pkBand[d] = pkBand[s]; pkGateTarget[d] = pkGateTarget[s];
        pkMag[d] = pkMag[s]; pkScore[d] = pkScore[s]; pkGhost[d] = pkGhost[s]; pkLow[d] = pkLow[s];
        pkBorn[d] = pkBorn[s]; pkSlot[d] = pkSlot[s];
    }
    pkFreq[0] = ch.lowHz;
    pkAmp[0] = pkAmpRaw[0] = pkAmpMeas[0] = ch.lowAmp;
    pkCr[0] = cr;
    pkCi[0] = ci;
    pkBin[0] = bin;
    pkBand[0] = -1;
    pkGateTarget[0] = 1.0f;
    pkMag[0] = 0.0f;
    pkScore[0] = 0.0f;
    pkGhost[0] = 0;
    pkLow[0] = 1;
    pkBorn[0] = 0;
    pkSlot[0] = -1;
    return np + 1;
}
} // namespace ss
