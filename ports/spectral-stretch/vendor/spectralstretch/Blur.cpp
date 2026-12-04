// Blur.cpp
// ----------------------------------------------------------------------------
// SpectralStretch engine: blur as visible ghost diffusion.
//
// the earlier pass-2a amplitude cross-blur is replaced by a real cloud of tracked
// ghost partials: frequencies/weights from a linear energy ramp, power-preserving amplitudes,
// deterministic decorrelated phases, master-channel stereo coherence. Split out of
// Partials.cpp so the per-hop pipeline stays readable; the step order is unchanged (step 6a,
// after the envelope lock and before the clones).
// ----------------------------------------------------------------------------

#include "SpectralEngine.h"

#include <algorithm>
#include <cmath>

namespace ss
{

// Step 6a: blur-diffusion ghost cloud.
//
// Replaces the earlier pass-2a amplitude cross-blur (Shaping.cpp) with real synthesis:
// each measured partial spawns a deterministic cloud of up to K = blurWidth ghosts, so the
// spectrograph shows the smear as neighbouring lines and the sound is a diffusion, not a
// re-weighting of the existing peaks. It runs AFTER the envelope lock (like the
// clones) for two reasons: the lock/gate/comp keep seeing the measured lines, and the cloud
// is then made of tracked bank slots (births, fades, release, takeSpectrumView).
//
// Frequency law: N = K/2 pairs at f_j * 2^(+/-m*step), m = 1..N, with the symmetric step
// step = kBlurStepOct * (1 - blurTension). blurTension converges the cloud: 0 keeps the
// +/-1/6-octave spacing, +1 collapses every ghost onto the source frequency, -1 doubles it.
// Pair m carries the linear ENERGY ramp e_m = (N-m+1)/(N+1) relative to the source; both
// ghosts of a pair use the amplitude weight sqrt(e_m), so the cloud falls towards the noise
// floor as the width grows. The source and its emitted ghosts are normalised so that
//     source^2 + sum(ghost^2) == source^2 at blurAmount 1,
// and blurAmount a scales the cloud's ENERGY share by a^2 (the old energy crossfade):
//     wsum = sum(weight^2), ghost = A*a*weight/sqrt(1+wsum),
//     source *= sqrt(1 - a^2*wsum/(1+wsum)).
// So every source's total power is preserved for every amount; 0 is the exact no-op path (no
// ghost is spawned, nothing is touched). The tension dial is capped at 99.99 % (displayed as
// 100 %): the ghosts sit on the source frequency to within a few hundredths of a cent, but the
// exact step-0 collapse is deliberately unreachable, so the coherent-copy phase/level
// pathologies cannot occur while every copy remains an audible partial.
//
// Phase / stereo: each ghost starts at its source's phase plus a deterministic golden-ratio
// offset indexed by the master source and the slot (never the channel), so the cloud adds
// power instead of a coherent copy of the source (no combing). The L/R relative phase is then
// imposed separately: `lockBlurGhostImage` sets R = L * q, with q = X_R(f_g) / X_L(f_g), the
// input's own image at the ghost's frequency. Frequencies likewise come from the MASTER
// channel's measured source list: channel 1 adopts them, so the cloud cannot drift apart (at
// collapse each channel keeps its own measured source frequency, a fraction of a bin apart, so
// the source still sorts ahead of its coincident ghosts in the tracker).
//
// Slot budget: measured peaks always win. `room = cap - np` (clones run after this and take
// what is left), the cloud is allocated in PAIRS to the loudest sources first, and the per
// source count is scaled down (K/2 pairs -> fewer) when the bank is full; a measured partial
// is never evicted. The source's share is recomputed for the emitted count, so a truncated
// cloud is still exactly power-preserving. Ghosts are marked pkGhost == 2 so they free-run
// (no phase lock) and are excluded from the measured/residual model.
int SpectralEngine::appendBlurGhosts (int np, const Params& p, bool master)
{
    // Host-supplied "feature off" value: exact no-op, no scratch is touched (the old path is
    // bit-identical; width/tension are inert).
    if (! (p.blurAmount > 0.0f))
        return np;

    const float amount = std::clamp (p.blurAmount, 0.0f, 1.0f);
    // Even-only width, 2..8: an odd stored value rounds up to the next even one (the
    // parameter exposes only 2/4/6/8; this also keeps old odd presets sane).
    int K = std::clamp (p.blurWidth, 2, kBlurMaxGhosts);
    if (K & 1) K = std::min (K + 1, kBlurMaxGhosts);
    const float tension = std::clamp (p.blurTension, -1.0f, 0.9999f);
    const float fMin = static_cast<float> (kLo) * binHz;
    const float fMax = static_cast<float> (kHi) * binHz;
    const int cap = std::min (bankSize, static_cast<int> (mergePeaks.size()));
    const int room = std::max (0, cap - np);
    // The master always publishes a plan, even an empty one: the other channel must
    // never adopt a stale plan from an earlier hop when this hop cannot spawn ghosts.
    if (master) { nBlurSrc = 0; nBlurGhost = 0; }
    if (room <= 0) return np;   // measured partials already fill the bank: no ghost slot

    const int nPairsMax = K / 2;

    // Pair weights and steps depend only on K and the tension, so evaluate them once per
    // hop. Slot order is +1,-1,+2,-2,...; both ghosts of a pair share the weight.
    float ratioUp[kBlurMaxGhosts], ratioDn[kBlurMaxGhosts], wPair[kBlurMaxGhosts];
    // Symmetric convergence: the same step on both sides, so +1 puts every ghost on the
    // source and -1 doubles the spread while the cloud stays balanced.
    const float step = kBlurStepOct * (1.0f - tension);
    for (int m = 1; m <= nPairsMax; ++m)
    {
        const float energy = static_cast<float> (nPairsMax - m + 1)
                             / static_cast<float> (nPairsMax + 1);
        wPair[m - 1] = std::sqrt (energy);
        ratioUp[m - 1] = std::exp2 (static_cast<float> (m) * step);
        ratioDn[m - 1] = std::exp2 (-static_cast<float> (m) * step);
    }

    // Complex main-FFT value at an arbitrary frequency, by linear interpolation of
    // the two neighbouring bins. The window's common phase cancels in the R/L ratio, so this
    // gives the input's true stereo image at the ghost's own frequency.
    auto specAt = [&] (float f, float& sr, float& si)
    {
        float pos = f / binHz;
        pos = std::clamp (pos, 0.0f, static_cast<float> (M - 1));
        const int i = static_cast<int> (pos);
        const int i1 = std::min (i + 1, M);
        const float t = pos - static_cast<float> (i);
        sr = re[static_cast<size_t> (i)] * (1.0f - t) + re[static_cast<size_t> (i1)] * t;
        si = im[static_cast<size_t> (i)] * (1.0f - t) + im[static_cast<size_t> (i1)] * t;
    };

    // ---- 1. plan (master) --------------------------------------------------------------
    // blurCount[j] is the number of ghost slots source j gets. nMax[j] is how many of its
    // slots fit in the synthesised band; only a prefix (whole pairs, plus the odd single at
    // the end) is ever used, so a source near Nyquist simply gets a smaller cloud.
    int nMax[kMaxPartials];
    if (master)
    {
        nBlurSrc = 0;
        nBlurGhost = 0;
        int totalMax = 0;
        for (int j = 0; j < np; ++j)
        {
            blurCount[static_cast<size_t> (j)] = 0;
            nMax[j] = 0;
            const float f = pkFreq[static_cast<size_t> (j)];
            if (! (f > 0.0f) || ! (pkAmp[static_cast<size_t> (j)] > 0.0f)) continue;
            int pairs = 0;
            for (int m = 1; m <= nPairsMax; ++m)
            {
                if (f * ratioDn[m - 1] >= fMin && f * ratioUp[m - 1] <= fMax) pairs = m;
                else break;
            }
            const int slots = 2 * pairs;
            nMax[j] = slots;
            totalMax += slots;
        }

        if (totalMax <= room)
        {
            for (int j = 0; j < np; ++j) blurCount[static_cast<size_t> (j)] = nMax[j];
        }
        else
        {
            // Build the loudness order once for the constrained cases (descending amplitude,
            // source index as the tie-break so the plan is deterministic).
            for (int j = 0; j < np; ++j) blurOrder[static_cast<size_t> (j)] = j;
            std::sort (blurOrder.begin(), blurOrder.begin() + np,
                       [&] (int a, int b)
                       {
                           const float aa = pkAmp[static_cast<size_t> (a)];
                           const float ba = pkAmp[static_cast<size_t> (b)];
                           if (aa > ba) return true;
                           if (aa < ba) return false;
                           return a < b;
                       });

            const int pairsPer = std::min (nPairsMax, room / (2 * np));
            int used = 0;
            if (pairsPer >= 1)
            {
                // Every source gets `pairsPer` pairs; the remaining slots go to the loudest
                // sources that still have valid pairs (the width of the full cloud may differ
                // by source near the band edges).
                for (int j = 0; j < np; ++j)
                {
                    const int c = 2 * std::min (pairsPer, nMax[j] / 2);
                    blurCount[static_cast<size_t> (j)] = c;
                    used += c;
                }
                for (int oi = 0; oi < np && used + 2 <= room; ++oi)
                {
                    const int j = blurOrder[static_cast<size_t> (oi)];
                    const int sparePairs = (nMax[j] - blurCount[static_cast<size_t> (j)]) / 2;
                    if (sparePairs <= 0) continue;
                    const int give = std::min (sparePairs, (room - used) / 2);
                    blurCount[static_cast<size_t> (j)] += 2 * give;
                    used += 2 * give;
                }
            }
            else
            {
                // Less than one pair per source: give whole pairs to the loudest sources, so a
                // truncated cloud stays symmetric.
                int pairsLeft = room / 2;
                for (int oi = 0; oi < np && pairsLeft > 0; ++oi)
                {
                    const int j = blurOrder[static_cast<size_t> (oi)];
                    if (nMax[j] < 2) continue;
                    blurCount[static_cast<size_t> (j)] = 2;
                    --pairsLeft;
                }
            }
        }

        // ---- 2. publish the source list + the plan --------------------------------------
        // EVERY measured source is published, including the ones that got no ghost (count 0):
        // the other channel must be able to tell "the master has this partial but gave it no
        // cloud" from "the master does not have this partial", otherwise a dense spectrum
        // matches a neighbour and adopts the wrong image/phase.
        for (int j = 0; j < np; ++j)
        {
            if (nBlurSrc >= static_cast<int> (blurSrc.size())) break;
            const int c = blurCount[static_cast<size_t> (j)];
            BlurSrc& e = blurSrc[static_cast<size_t> (nBlurSrc)];
            e.freq = pkFreq[static_cast<size_t> (j)];
            e.cr = pkCr[static_cast<size_t> (j)];
            e.ci = pkCi[static_cast<size_t> (j)];
            e.first = nBlurGhost;
            e.count = c;
            for (int s = 0; s < c; ++s)
            {
                if (nBlurGhost >= static_cast<int> (blurGhost.size())) { e.count = s; break; }
                const int m = s / 2 + 1;
                const bool up = (s & 1) == 0;
                const float ratio = up ? ratioUp[m - 1] : ratioDn[m - 1];
                const float wgt   = wPair[m - 1];
                const float gf = pkFreq[static_cast<size_t> (j)] * ratio;
                // Deterministic, channel-independent decorrelation offset (golden ratio).
                float ph = 0.61803398875f * static_cast<float> (nBlurSrc * kBlurMaxGhosts + s + 1);
                ph -= std::floor (ph);
                float sr = 0.0f, si = 0.0f;
                specAt (gf, sr, si);
                blurGhost[static_cast<size_t> (nBlurGhost)] =
                    BlurGhost { gf, wgt, kTwoPi * ph, sr, si };
                ++nBlurGhost;
            }
            ++nBlurSrc;
        }
    }
    else
    {
        // (non-master) `nMax` is not used: the count comes from the master's plan.
        (void) nMax;
    }

    // ---- 3. emit the cloud (both channels) ---------------------------------------------
    // For the master, the plan is blurSrc. For channel 1, match each measured peak to a
    // master source by frequency and adopt its frequency/weight/phase list, so a matched
    // ghost is at exactly the same frequency in both channels.
    int ng = 0;
    auto emitSource = [&] (int j, int first, int count, bool image, float srcFreq,
                           float srcCr, float srcCi)
    {
        if (count <= 0) return;
        const float A = pkAmp[static_cast<size_t> (j)];
        if (! (A > 0.0f)) return;
        int c = std::min (count, room - ng);
        if (c <= 0) return;
        float wsum = 0.0f;
        for (int s = 0; s < c; ++s)
        {
            const float w = blurGhost[static_cast<size_t> (first + s)].weight;
            wsum += w * w;
        }
        // Tension is capped at 99.99 % (displayed 100 %): the ghosts sit on the source
        // frequency to within a few hundredths of a cent, and the normal incoherent power
        // normalisation keeps every copy an audible partial (the exact step-0 collapse is
        // deliberately unreachable, so its coherent-copy phase/level pathologies cannot occur).
        const float norm = std::sqrt (1.0f + wsum);
        const float ghostScale = amount / norm;
        const float srcGain = std::sqrt (std::max (0.0f,
                                 1.0f - amount * amount * wsum / (1.0f + wsum)));
        for (int s = 0; s < c; ++s)
        {
            const BlurGhost& g = blurGhost[static_cast<size_t> (first + s)];
            // Decorrelated absolute phase (deterministic, shared L/R) so the cloud adds power,
            // not a coherent copy. The stereo image is imposed separately by the ghost image
            // lock, using the input's own image at f_g.
            float sn, cs;
            fastSinCos (g.phi, sn, cs);
            const float cr = pkCr[static_cast<size_t> (j)];
            const float ci = pkCi[static_cast<size_t> (j)];
            MergePeak& m = blurCloud[static_cast<size_t> (ng++)];
            const float ghostFreq = g.freq;
            m.freq = ghostFreq;
            m.amp = A * ghostScale * g.weight;
            m.cr = cr * cs - ci * sn;
            m.ci = ci * cs + cr * sn;
            m.gqr = 1.0f; m.gqi = 0.0f; m.gqOk = 0;
            if (image)
            {
                // q = X_R(f_g) / X_L(f_g), normalised: the input's stereo image at the ghost's
                // own frequency (a delay/polarity image rotates with frequency, so the source
                // bin's q would be wrong here). A ghost that lands exactly on its source
                // (tension +100 %) must use the source pair's measured image instead: the raw
                // bin value includes neighbouring-leakage that would rotate the collapsed
                // cloud away from the source's own pan.
                float qr = 0.0f, qi = 0.0f;
                const bool onSource = std::fabs (g.freq - srcFreq)
                                      <= 1.0e-6f * std::max (1.0f, srcFreq);
                if (onSource)
                {
                    qr = pkCr[static_cast<size_t> (j)] * srcCr
                         + pkCi[static_cast<size_t> (j)] * srcCi;
                    qi = pkCi[static_cast<size_t> (j)] * srcCr
                         - pkCr[static_cast<size_t> (j)] * srcCi;
                }
                else
                {
                    float sr = 0.0f, si = 0.0f;
                    specAt (g.freq, sr, si);
                    qr = sr * g.sre + si * g.sim;
                    qi = si * g.sre - sr * g.sim;
                }
                const float qn = std::sqrt (qr * qr + qi * qi);
                if (qn > 1.0e-20f)
                {
                    const float inv = 1.0f / qn;
                    m.gqr = qr * inv;
                    m.gqi = qi * inv;
                    m.gqOk = 1;
                }
            }
            m.ampMeas = 0.0f;
            m.gate = pkGateTarget[static_cast<size_t> (j)];
            m.bin = std::clamp (static_cast<int> (std::lround (ghostFreq / binHz)), 0, M);
            m.band = pkBand[static_cast<size_t> (j)];
            m.ghost = 2;
            m.ghostKey = first + s;
            m.low = pkLow[static_cast<size_t> (j)];
        }
        pkAmp[static_cast<size_t> (j)] = A * srcGain;
    };

    if (master)
    {
        for (int j = 0; j < np && j < nBlurSrc; ++j)
            if (blurCount[static_cast<size_t> (j)] > 0)
                emitSource (j, blurSrc[static_cast<size_t> (j)].first,
                            blurSrc[static_cast<size_t> (j)].count, false,
                            blurSrc[static_cast<size_t> (j)].freq, 0.0f, 0.0f);
    }
    else
    {
        int m = 0;
        for (int j = 0; j < np && m < nBlurSrc; ++j)
        {
            const float f = pkFreq[static_cast<size_t> (j)];
            bool matched = false;
            while (m < nBlurSrc)
            {
                const float mf = blurSrc[static_cast<size_t> (m)].freq;
                const float tol = std::max (binHz, 0.01f * std::max (f, mf));
                if (mf < f - tol) { ++m; continue; }
                if (mf > f + tol) break;
                const BlurSrc& ms = blurSrc[static_cast<size_t> (m)];
                if (ms.count > 0) emitSource (j, ms.first, ms.count, true, ms.freq, ms.cr, ms.ci);
                ++m;
                matched = true;
                break;
            }
            if (m >= nBlurSrc) break;
            if (matched) continue;
        }
    }

    if (ng <= 0) return np;

    // ---- 4. merge originals + cloud in ascending frequency -----------------------------
    std::stable_sort (blurCloud.begin(), blurCloud.begin() + ng,
                      [] (const MergePeak& a, const MergePeak& b) { return a.freq < b.freq; });
    int a = 0, b = 0, w = 0;
    while (a < np && b < ng)
    {
        if (pkFreq[static_cast<size_t> (a)] <= blurCloud[static_cast<size_t> (b)].freq)
        {
            const size_t si = static_cast<size_t> (a++), di = static_cast<size_t> (w++);
            mergePeaks[di] = MergePeak { pkFreq[si], pkAmp[si], pkCr[si], pkCi[si],
                                         pkAmpMeas[si], pkGateTarget[si], pkBin[si], pkBand[si], 0,
                                         pkLow[si], 1.0f, 0.0f, 0, pkGridSemis[si] };
        }
        else
        {
            mergePeaks[static_cast<size_t> (w++)] = blurCloud[static_cast<size_t> (b++)];
        }
    }
    while (a < np)
    {
        const size_t si = static_cast<size_t> (a++), di = static_cast<size_t> (w++);
        mergePeaks[di] = MergePeak { pkFreq[si], pkAmp[si], pkCr[si], pkCi[si],
                                     pkAmpMeas[si], pkGateTarget[si], pkBin[si], pkBand[si], 0,
                                     pkLow[si], 1.0f, 0.0f, 0, pkGridSemis[si] };
    }
    while (b < ng)
        mergePeaks[static_cast<size_t> (w++)] = blurCloud[static_cast<size_t> (b++)];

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



// Ghost-only stereo image lock at unit speed.
//
// The blur ghosts carry decorrelated absolute phases (power-safe), so their relative L/R
// phase must be imposed explicitly. Each ghost's q is the INPUT's own image at its frequency
// (computed by the spawner); this pass sets z_R = z_L * q, exactly like lockStereoImage does at
// non-unit speed. It touches only blur ghosts (qOk), so the measured partials and the default
// render are untouched, and the amplitudes (hence the source's own pan) are never changed.
//
// The pair is identified by the ghost's stable plan key, not by frequency: at tension +100 %
// all ghosts of a source sit on the source frequency (and several sources can share it), so a
// frequency walk would pair a ghost with a different one and give its image the wrong L phase.
void SpectralEngine::lockBlurGhostImage (Channel& ref, Channel& dst)
{
    if (nBlurGhost <= 0) return;
    if (static_cast<int> (blurKeySlot.size()) < nBlurGhost)
        blurKeySlot.assign (static_cast<size_t> (nBlurGhost), -1);
    for (int k = 0; k < nBlurGhost; ++k) blurKeySlot[static_cast<size_t> (k)] = -1;
    for (int i = 0; i < ref.orderCount; ++i)
    {
        const int s = ref.order[static_cast<size_t> (i)];
        const int k = ref.slotGhostKey[static_cast<size_t> (s)];
        if (k >= 0 && k < nBlurGhost) blurKeySlot[static_cast<size_t> (k)] = s;
    }
    for (int j = 0; j < dst.orderCount; ++j)
    {
        const int s = dst.order[static_cast<size_t> (j)];
        if (dst.ghostQOk[static_cast<size_t> (s)] == 0) continue;
        const int k = dst.slotGhostKey[static_cast<size_t> (s)];
        if (k < 0 || k >= nBlurGhost) continue;
        const int sr = blurKeySlot[static_cast<size_t> (k)];
        if (sr < 0) continue;
        // Reference continuity: the L ghost slot is the phase reference. If it changed (the
        // L cloud slot was reborn while this R slot persisted), setting R to the new slot's
        // absolute phase in one hop rotates it by the accumulated difference. Adopt the new
        // reference but skip this hop's write; the next hop with the same reference applies
        // only the small per-hop image correction. A fresh R ghost slot (ref -1) writes now.
        const int prevRef = dst.imgRefSlot[static_cast<size_t> (s)];
        const uint32_t prevBirth = dst.imgRefBirth[static_cast<size_t> (s)];
        const uint32_t curBirth = ref.birthGen[static_cast<size_t> (sr)];
        if (prevRef >= 0 && (prevRef != sr || prevBirth != curBirth))
        {
            dst.imgRefSlot[static_cast<size_t> (s)] = sr;
            dst.imgRefBirth[static_cast<size_t> (s)] = curBirth;
            continue;
        }
        dst.imgRefSlot[static_cast<size_t> (s)] = sr;
        dst.imgRefBirth[static_cast<size_t> (s)] = curBirth;
        const float qr = dst.ghostQr[static_cast<size_t> (s)];
        const float qi = dst.ghostQi[static_cast<size_t> (s)];
        const float zr = ref.bank.zr[static_cast<size_t> (sr)];
        const float zi = ref.bank.zi[static_cast<size_t> (sr)];
        const float nr = zr * qr - zi * qi;
        const float ni = zr * qi + zi * qr;
        const float zrOld = dst.bank.zr[static_cast<size_t> (s)];
        const float ziOld = dst.bank.zi[static_cast<size_t> (s)];
        const double fullStep = std::atan2 (ni * zrOld - nr * ziOld, nr * zrOld + ni * ziOld);
        const float corr = static_cast<float> (fullStep);
        // Spread the correction over the coming hop: the ghost's per-sample increment is
        // rotated instead of its state being overwritten, so the image write is
        // phase-continuous.
        const float ang = corr / static_cast<float> (hop);
        float ss, cc;
        fastSinCos (ang, ss, cc);
        const size_t ds = static_cast<size_t> (s);
        const float rr0 = dst.bank.rr[ds], ri0 = dst.bank.ri[ds];
        dst.bank.rr[ds] = rr0 * cc - ri0 * ss;
        dst.bank.ri[ds] = rr0 * ss + ri0 * cc;
    }
}


} // namespace ss
