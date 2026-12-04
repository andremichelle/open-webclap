// Leakage.cpp
// ----------------------------------------------------------------------------
// SpectralStretch engine: step-4 pass 1b, the JOINT (leakage-corrected) re-estimation of the
// measured partials, plus the exact long-window Hann kernel it needs.
//
// Step 4's three-bin log-parabolic estimator treats every peak as an ISOLATED windowed
// sinusoid, but a close neighbour's Hann lobe reaches into those three bins. This step
// subtracts the other peaks' exact complex lobes (and every peak's own negative-frequency
// image) from each peak's three measurement bins, then re-estimates it with the same
// estimator + calibration. Split out of Shaping.cpp so each module stays small and the
// algorithm keeps its own documented home (see architecture.md §2/§3).
// ----------------------------------------------------------------------------

#include "SpectralEngine.h"

#include <cmath>

namespace ss
{

namespace
{
    // One peak's complex contribution at a bin d bins away:
    //   (A/2)·e^{i phi}·e^{-i pi nu}·W^(nu-m),  W^ = W/(N/2)
    // with pre = (A/2)·e^{i phi}·e^{-i pi nu}. Returns false when the lobe is exactly zero
    // there (|d| >= 4 bins, where the periodic-Hann transform vanishes).
    inline bool hannLobe (float preR, float preI, float d, const float* kRe, const float* kIm,
                          float& rr, float& ii)
    {
        const float ad = std::fabs (d);
        if (ad >= 3.99f) return false;
        const float pos = ad * 32.0f;
        const int i = static_cast<int> (pos);
        const float fr = pos - static_cast<float> (i);
        const float wr = kRe[i] * (1.0f - fr) + kRe[i + 1] * fr;
        float wi = kIm[i] * (1.0f - fr) + kIm[i + 1] * fr;
        if (d < 0.0f) wi = -wi;                    // W(-d) = conj(W(d))
        rr = preR * wr - preI * wi;
        ii = preR * wi + preI * wr;
        return true;
    }
} // namespace

// Exact discrete periodic-Hann transform W(d), normalised by W(0) = n/2, tabulated
// for |d| in [0, 4) at 1/32-bin resolution, using the same analytic form as the residual's
// kernel (prepareNoise). The step-4 pass-1b leakage correction subtracts each partial's
// complex lobe from a neighbour's measurement bins, so it needs the complex kernel (phase
// included) at the LONG window length N, not the residual frame's nsN.
void SpectralEngine::buildLongKernel()
{
    kernNRe.assign (4 * 32 + 2, 0.0f);
    kernNIm.assign (4 * 32 + 2, 0.0f);
    const double dn = static_cast<double> (N);
    auto S = [dn] (double xx, double& sr, double& si)
    {
        const double mag = (std::fabs (xx) < 1.0e-9) ? dn
                         : std::sin (kPiDouble * xx) / std::sin (kPiDouble * xx / dn);
        const double ph = kPiDouble * xx * (dn - 1.0) / dn;
        sr = mag * std::cos (ph);
        si = mag * std::sin (ph);
    };
    for (size_t i = 0; i < kernNRe.size(); ++i)
    {
        const double d = static_cast<double> (i) / 32.0;
        double r0, i0, rp1, ip1, rm1, im1;
        S (d, r0, i0); S (d + 1.0, rp1, ip1); S (d - 1.0, rm1, im1);
        const double inv = 2.0 / dn;   // 1/W(0) = 2/N
        kernNRe[i] = static_cast<float> ((0.5 * r0 - 0.25 * rp1 - 0.25 * rm1) * inv);
        kernNIm[i] = static_cast<float> ((0.5 * i0 - 0.25 * ip1 - 0.25 * im1) * inv);
    }
}

// Step 4 pass 1b: joint (leakage-corrected) re-estimation of the measured peaks.
//
// Step 4's three-bin log-parabolic estimator treats every peak as an ISOLATED windowed
// sinusoid. A neighbouring partial's Hann lobe, however, reaches into the peak's three bins
// (only ~-31 dB down at 2.5 bins, ~-40 dB at 3 bins), so a close second partial biases the
// measured amplitude/phase/offset by an amount that BEATS at the frequency difference: the
// model then emits a spurious sideband the true signal does not have. Measured on two steady
// tones 68 Hz apart (N = 2048): wet-vs-dry SNR 43.9 dB, while the same tones far apart
// reconstruct at 101.6 dB - the leakage, not the tracker, is the error there.
//
// This step makes the model consistent: every peak's three measurement bins are corrected by
// subtracting the other (measured) peaks' exact complex lobes there, and the peak is
// re-estimated with the same estimator + calibration table. It is a Jacobi iteration (all
// corrections use the previous iteration's parameters, so the result is order-independent and
// L/R symmetric); a second iteration runs on the frames that need it (below).
//
// The exact relation for the long window is the residual model's (see subtractSinusoid): the
// complex value at bin k of a partial (A, phi) at nu = f·N/fs bins is
//     (A/2)·e^{i phi}·e^{-i pi nu}·W^(nu-k)              (positive-frequency lobe)
//   + conj of that at (nu+k)                             (negative-frequency image)
// with W^ = W/(N/2) from buildLongKernel(). The image reaches the positive bins only for
// nu < 4 (bass near the analyser's low cut), where it is the dominant bias: it inflates the
// partial's bin 0 by up to 2x and made 30 Hz reconstruct at 23.8 dB. The model contains both
// terms; only the positive lobe is kept from the peak's OWN contribution, because the
// re-estimation models the positive lobe alone.
//
// SPARSITY. The exact kernel is zero for |d| >= 4 bins, and a peak's three
// measurement bins lie within 1.5 bins of its own frequency, so a neighbour more than 5.5 bins
// away cannot reach any of them. Only the "active" peaks - those with a neighbour within 5.5
// bins, plus the low ones that receive the folded images (bins 0..3) - are modelled and
// re-estimated. Their active set is closed under "within 5.5 bins" (if i can reach j then j
// is within 5.5 bins of i), so dropping the others writes exactly zero into an active peak's
// bins: the correction is bit-identical, but a well-separated tonal signal (a single tone, a
// band-limited square, the bass rows) skips the whole two-pass sweep.
//
// SECOND STEP. One Jacobi step leaves a second-order residual that still costs
// ~2 dB on a close chord. A second step is taken only where that residual is a real line bias:
// the frame must be sparse (at most kLeakageMaxActive active peaks), the peak must sit in a
// *resolvable* cluster (a run of consecutive gaps < 5.5 bins with at most kLeakageMaxCluster
// active peaks), and it must be at least 3 bins from DC (below that its own image lies inside
// its measurement bins and the positive-lobe model is not valid). In a dense field of many
// overlapping lobes (noise, an aliased hard-edged square) the same step is a noise-fitting step
// with no accuracy gain (measured: white noise and prog-amen change within 0.01 dB, cost only),
// so dense frames keep the one step. The second step rebuilds the model only over the peaks
// that can reach the cluster's measurement bins (a 6.5-bin radius, i.e. the 5.5-bin reach plus
// the up-to-0.5-bin frequency shift between the pass-1 and iteration-1 estimates), then
// re-estimates the cluster. The corrected-parameter scratch is seeded from pass 1 for every
// peak, so a later iteration's model can read any peak's current parameters.
void SpectralEngine::leakageCorrect (int np)
{
    if (np < 1) return;

    const float nOverFs = static_cast<float> (N) / static_cast<float> (fs);
    const float ampScale = 4.0f / static_cast<float> (N);
    const float* R = re.data();
    const float* I = im.data();
    float* modRe = pkModRe.data();
    float* modIm = pkModIm.data();
    const float* kRe = kernNRe.data();
    const float* kIm = kernNIm.data();

    // ---- 0. the active set (ascending peak indices) ----------------------------------------
    // A neighbour can reach one of a peak's three bins only if |Δfreq| < 5.5 bins. The peak
    // list is in ascending frequency order, so checking the two immediate neighbours is
    // enough. Peaks at bins <= 6 also receive the low partials' negative-frequency images
    // (image lobe at bins 0..3), which are subtracted like any other leakage.
    int na = 0;
    for (int j = 0; j < np; ++j)
    {
        const float xj = pkFreq[static_cast<size_t> (j)] * nOverFs;
        bool act = (pkBin[static_cast<size_t> (j)] <= 6);
        if (!act && j > 0
            && xj - pkFreq[static_cast<size_t> (j - 1)] * nOverFs < 5.5f) act = true;
        if (!act && j + 1 < np
            && pkFreq[static_cast<size_t> (j + 1)] * nOverFs - xj < 5.5f) act = true;
        pkActiveFlag[static_cast<size_t> (j)] = act ? 1 : 0;
        if (act) pkActive[static_cast<size_t> (na++)] = j;
    }
    if (na == 0) return;   // every peak is isolated: pass-1 estimates are already exact

    // Seed the corrected parameters with the pass-1 estimates for EVERY peak, so a later
    // iteration's model can read any peak's current parameters (a peak that is isolated, or
    // outside the build set, keeps its pass-1 estimate rather than a stale value).
    for (int j = 0; j < np; ++j)
    {
        const size_t sj = static_cast<size_t> (j);
        pk2Freq[sj] = pkFreq[sj];
        pk2Amp[sj] = pkAmpRaw[sj];
        pk2Cr[sj] = pkCr[sj];
        pk2Ci[sj] = pkCi[sj];
    }

    // A dense field (more than kLeakageMaxActive active partials) takes the
    // first step only: there the second step re-fits noise, not a resolved few-line model.
    const int iters = (na > kLeakageMaxActive) ? 1 : kLeakageIters;

    // ---- 1./2. iterate: build the model, then re-estimate on the corrected bins ------------
    // One peak writes only its 7 kernel bins (+ its image bins for a low partial); every peak
    // then reads its 3 bins back out, minus its OWN lobe, so only the other peaks' leakage is
    // removed. Interpolating the 1/32-bin kernel table keeps the correction exact where the
    // estimate is sensitive (the outer two of the three bins).
    for (int it = 0; it < iters; ++it)
    {
        // Iteration 0: every active peak. Later iterations: only the resolvable clusters, with
        // the model rebuilt over the (wider) set of peaks that can reach their bins.
        const int* buildList = pkActive.data();
        const int* refineList = pkActive.data();
        int nb = na, nr = na;
        const float* srcFreq = (it == 0) ? pkFreq.data() : pk2Freq.data();
        const float* srcAmp  = (it == 0) ? pkAmpRaw.data() : pk2Amp.data();
        const float* srcCr   = (it == 0) ? pkCr.data() : pk2Cr.data();
        const float* srcCi   = (it == 0) ? pkCi.data() : pk2Ci.data();

        if (it > 0)
        {
            // The second step is a local refinement of *resolvable* clusters: a run of
            // consecutive gaps < 5.5 bins with at most kLeakageMaxCluster active peaks. A lone
            // partial (run of one) has no leakage to re-estimate, and a partial below 3 bins
            // (x < 3) has its negative-frequency image inside its own measurement bins, so the
            // positive-lobe model the re-estimation assumes is not valid there - both are left
            // out (measured: the near-DC case cost 1.9 dB on the 0.5x 30 Hz row).
            for (int j = 0; j < np; ++j) pkTightFlag[static_cast<size_t> (j)] = 0;
            int runStart = 0;
            for (int j = 1; j <= np; ++j)
            {
                const bool brk = (j == np)
                    || (pkFreq[static_cast<size_t> (j)] - pkFreq[static_cast<size_t> (j - 1)]) * nOverFs >= 5.5f;
                if (!brk) continue;
                if (j - runStart <= kLeakageMaxCluster)
                    for (int q = runStart; q < j; ++q) pkTightFlag[static_cast<size_t> (q)] = 1;
                runStart = j;
            }

            nr = 0;
            for (int j = 0; j < np; ++j)
                if (pkTightFlag[static_cast<size_t> (j)] && pkActiveFlag[static_cast<size_t> (j)]
                    && pkFreq[static_cast<size_t> (j)] * nOverFs >= 3.0f)
                    pkRefine[static_cast<size_t> (nr++)] = j;
            if (nr == 0) break;   // no resolvable cluster: the first step is final

            // Build set: every peak within 6.5 bins of ANY refine peak (walk out from each one,
            // so a chain of several peaks inside one lobe is included, not just the immediate
            // neighbours). Its lobes are what the re-estimation subtracts. The radius carries a
            // 1-bin margin over the 5.5-bin reach because the frequencies here are the pass-1
            // values while the model is the iteration-1 estimate (up to 0.5 bin apart).
            for (int j = 0; j < np; ++j) pkTightFlag[static_cast<size_t> (j)] = 0;
            for (int a = 0; a < nr; ++a)
            {
                const int t = pkRefine[static_cast<size_t> (a)];
                const float xt = pkFreq[static_cast<size_t> (t)] * nOverFs;
                pkTightFlag[static_cast<size_t> (t)] = 1;
                for (int i = t - 1; i >= 0 && xt - pkFreq[static_cast<size_t> (i)] * nOverFs < 6.5f; --i)
                    pkTightFlag[static_cast<size_t> (i)] = 1;
                for (int i = t + 1; i < np && pkFreq[static_cast<size_t> (i)] * nOverFs - xt < 6.5f; ++i)
                    pkTightFlag[static_cast<size_t> (i)] = 1;
            }
            nb = 0;
            for (int j = 0; j < np; ++j)
                if (pkTightFlag[static_cast<size_t> (j)]) pkBuild2[static_cast<size_t> (nb++)] = j;
            buildList = pkBuild2.data();
            refineList = pkRefine.data();
        }

        int binLo = M, binHi = 0;
        for (int a = 0; a < nb; ++a)
        {
            const int j = buildList[a];
            const int k0 = static_cast<int> (std::floor (srcFreq[j] * nOverFs));
            binLo = std::min (binLo, std::max (k0 - 3, 0));
            binHi = std::max (binHi, std::min (k0 + 3, M));
        }
        for (int k = binLo; k <= binHi; ++k) { modRe[k] = 0.0f; modIm[k] = 0.0f; }

        for (int a = 0; a < nb; ++a)
        {
            const int j = buildList[a];
            const size_t sj = static_cast<size_t> (j);
            const float x = srcFreq[j] * nOverFs;
            float s, c;
            fastSinCos (kPi * x, s, c);                // e^{i pi nu}
            const float amp = 0.25f * static_cast<float> (N) * srcAmp[j];
            const float cr = srcCr[j], ci = srcCi[j];
            const float pr = amp * (cr * c + ci * s);  // (A/2)·e^{i phi}·e^{-i pi nu}
            const float pim = amp * (ci * c - cr * s);

            const int k = pkBin[sj];
            const int kl = k > 0 ? k - 1 : 0, kh = k < M ? k + 1 : M;
            const int k0 = static_cast<int> (std::floor (x));
            float* ownRe = &pkOwnRe[3 * sj];
            float* ownIm = &pkOwnIm[3 * sj];
            ownRe[0] = ownIm[0] = ownRe[1] = ownIm[1] = ownRe[2] = ownIm[2] = 0.0f;
            // Interior peaks (x >= 4, window entirely inside [0, M]) take the
            // 8-wide kernel path: the 7 lobe distances x-m are contiguous, so the interpolation
            // indices/weights are gathered and the same per-lane arithmetic as hannLobe runs in
            // SIMD. Adding each lobe with a maskstore keeps the per-bin accumulation order
            // (peaks ascend), so the model is bit-identical. Low peaks keep the scalar path
            // (their negative-frequency image lies in bins 0..3).
#if defined(__AVX2__)
            if (x >= 4.0f && k0 >= 3 && k0 + 4 <= M)
            {
                const __m256 xv = _mm256_set1_ps (x);
                const __m256 mv = _mm256_add_ps (_mm256_set1_ps (static_cast<float> (k0 - 3)),
                                                 _mm256_setr_ps (0, 1, 2, 3, 4, 5, 6, 7));
                const __m256 dv = _mm256_sub_ps (xv, mv);                 // x - m
                const __m256 signBit = _mm256_set1_ps (-0.0f);
                const __m256 ad = _mm256_andnot_ps (signBit, dv);
                const __m256 pos = _mm256_mul_ps (ad, _mm256_set1_ps (32.0f));
                const __m256i ii = _mm256_cvttps_epi32 (pos);
                const __m256 fr = _mm256_sub_ps (pos, _mm256_cvtepi32_ps (ii));
                const __m256 omfr = _mm256_sub_ps (_mm256_set1_ps (1.0f), fr);
                const __m256 kr0 = _mm256_i32gather_ps (kRe, ii, 4);
                const __m256 kr1 = _mm256_i32gather_ps (kRe + 1, ii, 4);
                const __m256 ki0 = _mm256_i32gather_ps (kIm, ii, 4);
                const __m256 ki1 = _mm256_i32gather_ps (kIm + 1, ii, 4);
                const __m256 wr = _mm256_add_ps (_mm256_mul_ps (kr0, omfr), _mm256_mul_ps (kr1, fr));
                __m256 wi = _mm256_add_ps (_mm256_mul_ps (ki0, omfr), _mm256_mul_ps (ki1, fr));
                const __m256 dneg = _mm256_cmp_ps (dv, _mm256_setzero_ps(), _CMP_LT_OQ);
                wi = _mm256_xor_ps (wi, _mm256_and_ps (dneg, signBit));   // W(-d) = conj(W(d))
                // lane 7 is m = k0+4 (outside the 7-lobe window). hannLobe also returns
                // false for ad >= 3.99 (only possible for the m = k0-3 lobe when frac >= 0.99),
                // so both masks gate the accumulate exactly like the scalar path.
                const __m256 valid = _mm256_cmp_ps (ad, _mm256_set1_ps (3.99f), _CMP_LT_OQ);
                const __m256i keep = _mm256_and_si256 (_mm256_setr_epi32 (-1, -1, -1, -1, -1, -1, -1, 0),
                                                       _mm256_castps_si256 (valid));
                const __m256 preR = _mm256_set1_ps (pr), preI = _mm256_set1_ps (pim);
                const __m256 rr = _mm256_sub_ps (_mm256_mul_ps (preR, wr), _mm256_mul_ps (preI, wi));
                const __m256 ri = _mm256_add_ps (_mm256_mul_ps (preR, wi), _mm256_mul_ps (preI, wr));
                _mm256_maskstore_ps (modRe + k0 - 3, keep,
                                     _mm256_add_ps (_mm256_loadu_ps (modRe + k0 - 3), rr));
                _mm256_maskstore_ps (modIm + k0 - 3, keep,
                                     _mm256_add_ps (_mm256_loadu_ps (modIm + k0 - 3), ri));
                float rrv[8], riv[8];
                _mm256_storeu_ps (rrv, rr);
                _mm256_storeu_ps (riv, ri);
                for (int b = 0; b < 3; ++b)
                {
                    const int m = (b == 0) ? kl : (b == 1 ? k : kh);
                    if (m >= k0 - 3 && m <= k0 + 3
                        && std::fabs (x - static_cast<float> (m)) < 3.99f)
                    {
                        ownRe[b] = rrv[m - k0 + 3];
                        ownIm[b] = riv[m - k0 + 3];
                    }
                }
            }
            else
#endif
            {
            for (int m = std::max (k0 - 3, 0); m <= k0 + 3 && m <= M; ++m)
            {
                float rr, ii;
                if (! hannLobe (pr, pim, x - static_cast<float> (m), kRe, kIm, rr, ii)) continue;
                modRe[m] += rr; modIm[m] += ii;
                if (m >= kl && m <= kh) { ownRe[m - k + 1] = rr; ownIm[m - k + 1] = ii; }
            }
            if (x < 4.0f)   // the image lobe lives at bin -nu (folded onto the low bins)
                for (int m = 0, me = std::min (static_cast<int> (4.0f - x), M); m <= me; ++m)
                {
                    float rr, ii;
                    if (! hannLobe (pr, pim, x + static_cast<float> (m), kRe, kIm, rr, ii)) continue;
                    modRe[m] += rr;                // conj(pre·W^(nu+m)) is part of the model
                    modIm[m] -= ii;
                }
            }
        }

        for (int a = 0; a < nr; ++a)
        {
            const int j = refineList[a];
            const size_t sj = static_cast<size_t> (j);
            const int k = pkBin[sj];
            const int mb[3] = { k > 0 ? k - 1 : 0, k, k < M ? k + 1 : M };
            const float* ownRe = &pkOwnRe[3 * sj];
            const float* ownIm = &pkOwnIm[3 * sj];
            float pr[3], pi[3], subMag = 0.0f;
            for (int b = 0; b < 3; ++b)
            {
                const float cr = modRe[mb[b]] - ownRe[b];
                const float ci = modIm[mb[b]] - ownIm[b];
                pr[b] = R[mb[b]] - cr;
                pi[b] = I[mb[b]] - ci;
                if (b == 1) subMag = std::sqrt (cr * cr + ci * ci);
            }
            const float measMag = pkMag[sj];   // == |X[k]| (pickPeaks stored sqrt(P[k]) for this bin)

            // The correction is a no-op far below the model's own accuracy (0.1% of the peak
            // bin): a well-separated peak whose neighbours' lobes do not even reach it keeps
            // its estimate.
            const float p0 = pr[0] * pr[0] + pi[0] * pi[0];
            const float p1 = pr[1] * pr[1] + pi[1] * pi[1];
            const float p2 = pr[2] * pr[2] + pi[2] * pi[2];
            if (!(p1 > 0.0f) || !(subMag > 1.0e-3f * measMag))
            {
                pk2Freq[sj] = srcFreq[j];
                pk2Amp[sj] = srcAmp[j];
                pk2Cr[sj] = srcCr[j];
                pk2Ci[sj] = srcCi[j];
                continue;
            }
            const float l0 = fastLog (p0 + 1.0e-30f);
            const float l1 = fastLog (p1 + 1.0e-30f);
            const float l2 = fastLog (p2 + 1.0e-30f);
            const float den = l0 - 2.0f * l1 + l2;
            // A FLAT profile after the correction has no measurable lobe curvature, so it is not
            // a resolvable isolated sinusoid (an exactly flat windowed-impulse spectrum is the
            // clearest case): the isolated-peak estimate is kept.
            if (den >= -1.0e-6f)
            {
                pk2Freq[sj] = srcFreq[j];
                pk2Amp[sj] = srcAmp[j];
                pk2Cr[sj] = srcCr[j];
                pk2Ci[sj] = srcCi[j];
                continue;
            }
            const float pb = std::clamp (0.5f * (l0 - l2) / den, -0.5f, 0.5f);
            const float pos = (pb + 0.5f) * static_cast<float> (kCalibPoints - 1);
            const int i0 = std::min (static_cast<int> (pos), kCalibPoints - 2);
            const float t = pos - static_cast<float> (i0);
            const float delta = calibDelta[static_cast<size_t> (i0)] * (1.0f - t) + calibDelta[static_cast<size_t> (i0 + 1)] * t;
            const float gain = calibGain[static_cast<size_t> (i0)] * (1.0f - t) + calibGain[static_cast<size_t> (i0 + 1)] * t;

            pk2Freq[sj] = (static_cast<float> (k) + delta) * binHz;
            pk2Amp[sj] = std::sqrt (p1) * gain * ampScale;
            const float inv = 1.0f / std::sqrt (p1);
            float cr = pr[1] * inv, ci = pi[1] * inv;
            if (k & 1) { cr = -cr; ci = -ci; }
            pk2Cr[sj] = cr;
            pk2Ci[sj] = ci;
        }
    }

    // ---- 3. commit the active peaks --------------------------------------------------------
    for (int a = 0; a < na; ++a)
    {
        const size_t sj = static_cast<size_t> (pkActive[static_cast<size_t> (a)]);
        pkFreq[sj] = pk2Freq[sj];
        pkAmpRaw[sj] = pk2Amp[sj];
        pkCr[sj] = pk2Cr[sj];
        pkCi[sj] = pk2Ci[sj];
    }
}

} // namespace ss
