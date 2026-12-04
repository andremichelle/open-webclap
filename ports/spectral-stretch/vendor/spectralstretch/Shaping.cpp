// Shaping.cpp
// ----------------------------------------------------------------------------
// SpectralStretch engine: the v5 artistic shaping stages.
// (Split out of the former single-header engine; behaviour unchanged.)
//
//   refinePeaks()         step 4: refine freq/amp/phase, sine limiter, spectral tilt
// (pass 1b: calls Leakage.cpp's leakageCorrect)
//   applySpectralGate()   step 5: spectral gate target (SpectralSuite law) + energy comp
//   envelopeLock()        step 6: short-window band-energy lock (attack boost / echo cut)
//
// Every stage is an exact identity at its default parameter value, so the
// v4 identity test (run_tests) keeps passing while any of them is disabled.
// ----------------------------------------------------------------------------

#include "SpectralEngine.h"

#include <cmath>

namespace ss
{

// ---- step 4: sub-bin calibration ---------------------------------
// A pure tone at sub-bin offset delta (relative to its peak bin k) of the engine's
// periodic Hann window (w[i] = 0.5(1 - cos(2 pi i / N))) reads |W(delta+1)|, |W(delta)|,
// |W(delta-1)| in bins k-1, k, k+1, where
//   W(d) = sum_i w[i] e^{i 2 pi d i / N} = 0.5 S(d) - 0.25 S(d+1) - 0.25 S(d-1)
//   S(x) = e^{i pi x (N-1)/N} sin(pi x) / sin(pi x / N)      (S(0) = N).
//
// refinePeaks() estimates the sub-bin with the 3-bin log-parabolic fit
//   pb = 0.5 (l0 - l2) / (l0 - 2 l1 + l2),
// which is a strictly monotone but BIASED function pb(delta) of the true offset
// (e.g. 220.00 Hz at 48 kHz / N = 2048 is placed at 220.307 Hz, so at fractional
// playback speeds the rotor beats against the source). buildCalibration() inverts
// that map once per FFT size by bisection, and stores the exact peak-amplitude
// correction gain(delta) = |W(0)|/|W(delta)| at each point. (pb is scale-invariant,
// so the map is identical in the power and amplitude domains; the engine's fastLog and
// fastSinCos differ from std::log/std::sin by < 1e-7, far below the table's resolution.)
//
// Cost. This one-shot table is the only millisecond-scale event in the
// plugin (prepare()/reprepare()) and it is why a mid-playback FFT-size change used to stall
// the audio thread for 67-69 ms. It used to be 50 bisection steps/point over the full
// [-0.5, 0.5] bracket with libm trig: measured 32 ms at N = 32768, -O3, 4096 points, i.e.
// ~93 % of prepare(). Two changes cut it to ~20 ms and leave the table BIT-IDENTICAL (the
// rendered audio and every §1/§1b golden line are unchanged):
//  - 30 bisection steps. The residual bracket width is 2^-30 of the (already tight) start
//    bracket below, i.e. ~1e-11 bins - far below the table's own 1/(kCalibPoints-1) =
//    2.4e-4-bin resolution, the ~1e-7-bin estimator accuracy (see above) and even the float
//    unit in the last place (~3e-8 at |delta| = 0.5).
//  - the start bracket is warm-started from the previous table point (pb(delta) is strictly
//    monotone, so delta_i > delta_{i-1}, and the table advances ~2.4e-4 bins/point). The
//    defensive expansion loop keeps it correct for every N.
// (The engine's fastSinCos would make this ~8 ms, but it moves the -60 dBFS sine row by
// 0.18 dB; the double-precision table below keeps audio bit-identical, which is worth more.)
// The over-promising "50 steps -> ~1e-15 bins" comment is gone: the table's accuracy is
// bounded by its 1/4096-bin resolution, not by the bisection depth.
namespace
{
    struct HannS { double mag, ph; };

    inline HannS hannS (double x, double N)
    {
        HannS s;
        if (std::fabs (x) < 1.0e-12) { s.mag = N; s.ph = 0.0; return s; }   // S(0) = N
        s.mag = std::sin (kPiDouble * x) / std::sin (kPiDouble * x / N);
        s.ph = kPiDouble * x * (N - 1.0) / N;
        return s;
    }

    // |W(d)| assembled from the S values of d, d+1 and d-1 in the original operand order.
    inline double hannWinMagFrom (const HannS& s0, const HannS& sPlus, const HannS& sMinus)
    {
        const double re = 0.5 * s0.mag * std::cos (s0.ph) - 0.25 * sPlus.mag * std::cos (sPlus.ph)
                          - 0.25 * sMinus.mag * std::cos (sMinus.ph);
        const double im = 0.5 * s0.mag * std::sin (s0.ph) - 0.25 * sPlus.mag * std::sin (sPlus.ph)
                          - 0.25 * sMinus.mag * std::sin (sMinus.ph);
        return std::hypot (re, im);
    }

    inline double hannWinMag (double d, double N)
    {
        return hannWinMagFrom (hannS (d, N), hannS (d + 1.0, N), hannS (d - 1.0, N));
    }
} // namespace

void SpectralEngine::buildCalibration()
{
    calibDelta.assign (static_cast<size_t> (kCalibPoints), 0.0f);
    calibGain.assign (static_cast<size_t> (kCalibPoints), 1.0f);

    const double nD = static_cast<double> (N);
    const double w0 = hannWinMag (0.0, nD);

    // pb(delta): the exact refinePeaks() formula applied to an isolated tone
    auto pbOf = [nD] (double delta) -> double
    {
        // The three hannWinMag calls used S at delta-2..delta+2 nine
        // times; evaluate each S once and share it. hannS is pure, so the values (and the
        // re/im operand order below) are unchanged - the table stays bit-identical.
        const HannS sm2 = hannS (delta - 2.0, nD);
        const HannS sm1 = hannS (delta - 1.0, nD);
        const HannS s0  = hannS (delta, nD);
        const HannS sp1 = hannS (delta + 1.0, nD);
        const HannS sp2 = hannS (delta + 2.0, nD);

        const double l0 = std::log (hannWinMagFrom (sp1, sp2, s0) + 1.0e-30);
        const double l1 = std::log (hannWinMagFrom (s0, sp1, sm1) + 1.0e-30);
        const double l2 = std::log (hannWinMagFrom (sm1, s0, sm2) + 1.0e-30);
        const double den = l0 - 2.0 * l1 + l2;
        const double pb = (den < -1.0e-6) ? 0.5 * (l0 - l2) / den : 0.0;
        return std::min (0.5, std::max (-0.5, pb));
    };

    double prev = -0.5;   // strictly monotone: delta_i > delta_{i-1}
    for (int i = 0; i < kCalibPoints; ++i)
    {
        const double pb = -0.5 + static_cast<double> (i) / static_cast<double> (kCalibPoints - 1);

        // warm bracket: the table moves ~2.4e-4 bins/point; 0.01 is a generous margin. The
        // expansion loop only runs if a future change to the estimator makes the step > margin.
        double lo = prev;
        double hi = std::min (0.5, lo + 0.01);
        while (hi < 0.5 && pbOf (hi) < pb) hi = std::min (0.5, hi + 0.01);

        // invert the monotone pb(delta) by bisection (30 steps -> ~1e-11 bins, i.e. far
        // below the 2.4e-4-bin table resolution; see the note above)
        for (int it = 0; it < 30; ++it)
        {
            const double mid = 0.5 * (lo + hi);
            if (pbOf (mid) < pb) lo = mid; else hi = mid;
        }
        const double delta = 0.5 * (lo + hi);
        prev = delta;
        calibDelta[static_cast<size_t> (i)] = static_cast<float> (delta);
        calibGain[static_cast<size_t> (i)] = static_cast<float> (w0 / hannWinMag (delta, nD));
    }
}

// Step 4, pass 1 for ONE measured peak: sub-bin frequency, calibration-corrected amplitude and
// the phase at the centre of the (symmetric) window. Shared by refinePeaks (kept peaks) and by
// step 3's per-octave selection (the dropped peaks' power is measured with it).
void SpectralEngine::refineMeasuredPeak (const float* P, const float* R, const float* I, int k, float mag,
                                         float& freq, float& ampRaw, float& cr, float& ci) const noexcept
{
    const float l0 = fastLog (P[k - 1] + 1.0e-30f);
    const float l1 = fastLog (P[k] + 1.0e-30f);
    const float l2 = fastLog (P[k + 1] + 1.0e-30f);
    const float den = l0 - 2.0f * l1 + l2;

    // Sub-bin position and peak-amplitude correction via the calibration table
    // buildCalibration: the 3-bin log-parabolic fit below is a monotone
    // but biased function of the true offset delta; the table inverts it exactly.
    // Flat profiles (den >= -1e-6, e.g. a noise floor) fall back to the bin centre
    // with no correction, as before.
    float delta = 0.0f, gain = 1.0f;
    if (den < -1.0e-6f)
    {
        const float pb = std::clamp (0.5f * (l0 - l2) / den, -0.5f, 0.5f);
        const float pos = (pb + 0.5f) * static_cast<float> (kCalibPoints - 1);
        const int i0 = std::min (static_cast<int> (pos), kCalibPoints - 2);   // keep i0+1 in range
        const float t = pos - static_cast<float> (i0);
        delta = calibDelta[static_cast<size_t> (i0)] * (1.0f - t) + calibDelta[static_cast<size_t> (i0 + 1)] * t;
        gain = calibGain[static_cast<size_t> (i0)] * (1.0f - t) + calibGain[static_cast<size_t> (i0 + 1)] * t;
    }

    const float ampScale = 4.0f / static_cast<float> (N);   // Hann coherent gain
    freq = (static_cast<float> (k) + delta) * binHz;
    ampRaw = mag * gain * ampScale;

    // phase of the sinusoid at the CENTRE of the (symmetric) window: arg X[k] + pi*k
    const float inv = 1.0f / (mag + 1.0e-30f);
    if (k & 1) { cr = -R[k] * inv; ci = -I[k] * inv; }
    else       { cr =  R[k] * inv; ci =  I[k] * inv; }
}

// Step 4: refine frequency / amplitude / phase of each kept peak, then optionally warp the
// amplitude envelope (formant), then apply the Sine Limiter and Spectral Tilt (v5 shaping).
// The unshaped, UNWARPED measured amplitude is stored as pkAmpRaw for the envelope lock's
// energy error, so the lock (like tilt/limiter) does not fight the formant.
// Blur is no longer a pass here: it is the ghost-diffusion spawner in Partials.cpp.
void SpectralEngine::refinePeaks (const float* P, const float* R, const float* I, int np, const Params& p, float& ePart)
{
    ePart = 0.0f;
    // A TRUE PER-PARTIAL CEILING with ONE GLOBAL makeup: the limiter caps every partial
    // to the same ceiling, so at a deep setting all partials converge to one amplitude (a
    // flat spectrum, no band structure), and one global gain
    // `clamp(sqrt(ePre/ePost), 1, kMakeupMax)` restores the TOTAL partial energy
    // ("compress + makeup"). A signal with a single partial is the identity of any
    // energy-preserving global makeup: the stage still caps it, the makeup then restores
    // that one partial's energy. This is a loudness/spectral-distortion tool, not a
    // per-partial loudness reducer.
    // The limiter is off (threshold >= 1 or <= 0) in every default render: the pass and the
    // makeup are then skipped entirely, which keeps limiter-off bit-identical and free.
    const float limT = p.sineLimiterThreshold;
    const bool limiterOn = (limT > 0.0f && limT < 1.0f);
    // The fixed knee saturates once the content is far above it: every limited
    // partial lands in [0.1*t, t] and -24/-46/-96 dB would give almost the same result. The dB
    // setting therefore also sets a depth d in [0,1] (0 at 0 dB, 1 at -96 dB) and blends the
    // limited amplitude geometrically toward the measured one,
    //     A' = A_pre * (A_lim/A_pre)^d,
    // so the flattening grows smoothly across the whole range instead of saturating by ~-40 dB.
    // 0 dB is still exactly off (the pass is skipped).
    float limDepth = 0.0f;
    if (limiterOn)
        limDepth = std::clamp (-20.0f * std::log10 (limT) / 96.0f, 0.0f, 1.0f);
    float limPost = 0.0f;   // total post-limiter partial energy (for the global makeup)

    // ---- pass 1: measured frequency, unwarped amplitude, measured phase ------------------
    // The measured peaks are in ascending frequency order (pickPeaks keeps them sorted).
    for (int j = 0; j < np; ++j)
    {
        const size_t sj = static_cast<size_t> (j);
        const int k = pkBin[sj];
        // Unwarped measured amplitude (before the formant warp, the Spectral Tilt and the
        // Sine Limiter). At the default settings this is bit-identical to the shaped value.
        refineMeasuredPeak (P, R, I, k, pkMag[sj],
                            pkFreq[sj], pkAmpRaw[sj], pkCr[sj], pkCi[sj]);
    }

    // ---- pass 1b: joint (leakage-corrected) re-estimation ------------------------
    // A neighbour's Hann lobe biases the isolated-peak estimate (see leakageCorrect).
    leakageCorrect (np);

    // ---- fold the bank cap's dropped power into the kept peaks -------------------
    // The step-3 per-octave selection dropped some peaks; their measured power is summed per
    // band (foldDrop) and is now spread uniformly over the kept peaks of the same band. Runs
    // AFTER the measurement (pass 1/1b) so the folded value is an ordinary measured amplitude,
    // and before pass 2 so the formant/tilt/limiter/ePart all see it. No-op when nothing was
    // dropped (the default Auto 2048 render).
    applyBankFold (np);

    // ---- pass 2: formant envelope warp, tilt, limiter, energy -----------------------------
    // Formant = AMPLITUDE-envelope warp, never a frequency shift: each partial
    // keeps its measured frequency (the note/pitch is unchanged) but takes its amplitude
    // from the envelope sampled at f_j / r, r = 2^(formantSemis/12). The envelope is the
    // piecewise-linear interpolation of the ascending (pkFreq, pkAmpRaw) measured peak list
    // in LOG frequency, flat-extrapolated outside the measured range (clamp to the first /
    // last measured peak). Both pkFreq[j] and pkFreq[j]/r are monotone in j, so one merged
    // cursor keeps the whole pass O(np) (no O(np^2) scan).
    // The == 0.0f test is intentional: formantSemis is a host-supplied APVTS value where
    // exactly 0.0 means "warp off / no-op"; the warp is then skipped entirely and
    // A = pkAmpRaw[j], which is bit-identical to the default render.
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wfloat-equal"
#endif
    const bool warp = (p.formantSemis != 0.0f);
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
    const float r = warp ? std::exp2 (p.formantSemis * (1.0f / 12.0f)) : 1.0f;

    // The formant warp must be ENERGY-NEUTRAL (change the balance, not the
    // loudness): normalize the warped partial amplitudes to the unwarped total energy.
    // At residual 0 the step-5 comp normalizes the sines to the source frame anyway, but at
    // residual 1 the comp is a no-op by design (the layer supplies the gap) - without this
    // normalization a formant shift would change the total wet level by several dB, and the
    // measured residual (the input minus the *unwarped* model) cannot compensate it without
    // becoming a noise booster. Normalizing here keeps ePart on the source scale, so the
    // warped residual layer (updateNoise) superposes at the no-transform level.
    // warp == false skips the pre-pass entirely: the loop below is bit-identical.
    float warpGain = 1.0f;
    if (warp)
    {
        float eWarp = 0.0f, eRaw = 0.0f;
        int q = 0;   // merged cursor: pkFreq[q] <= f_j/r < pkFreq[q+1] (once past the low end)
        for (int j = 0; j < np; ++j)
        {
            const float freq = pkFreq[static_cast<size_t> (j)];
            const float w = freq / r;
            while (q + 1 < np && pkFreq[static_cast<size_t> (q + 1)] < w) ++q;

            float A;
            if (w <= pkFreq[0])                       A = pkAmpRaw[0];
            else if (w >= pkFreq[static_cast<size_t> (np - 1)]) A = pkAmpRaw[static_cast<size_t> (np - 1)];
            else
            {
                const float f0 = pkFreq[static_cast<size_t> (q)];
                const float f1 = pkFreq[static_cast<size_t> (q + 1)];
                const float t = (fastLog (w) - fastLog (f0)) / std::max (fastLog (f1) - fastLog (f0), 1.0e-30f);
                A = pkAmpRaw[static_cast<size_t> (q)]
                    + t * (pkAmpRaw[static_cast<size_t> (q + 1)] - pkAmpRaw[static_cast<size_t> (q)]);
            }
            pkAmp[static_cast<size_t> (j)] = A;
            eWarp += 0.5f * A * A;
            eRaw  += 0.5f * pkAmpRaw[static_cast<size_t> (j)] * pkAmpRaw[static_cast<size_t> (j)];
        }
        if (eWarp > 1.0e-20f) warpGain = std::sqrt (eRaw / eWarp);
        for (int j = 0; j < np; ++j) pkAmp[static_cast<size_t> (j)] *= warpGain;
    }

    // Pass 2a (the old amplitude cross-blur) is gone: Blur is now a ghost-diffusion
    // spawner after the envelope lock (Partials.cpp appendBlurGhosts, step 6a), so that the
    // spectrograph shows the cloud as real partials. Everything below is the unchanged
    // formant -> tilt -> limiter path; blurAmount no longer touches refinePeaks.
    const float* baseAmp = warp ? pkAmp.data() : pkAmpRaw.data();

    for (int j = 0; j < np; ++j)
    {
        const float freq = pkFreq[static_cast<size_t> (j)];
        float A = baseAmp[static_cast<size_t> (j)];

        // Spectral tilt (artistic balance shift) is applied first, then the Sine Limiter
        // caps the resulting (post-tilt) level. The limiter therefore limits the final
        // level, and the step-5 compensation references the post-tilt, pre-limiter energy
        // below, so it exempts the limiter's reduction without changing how the tilt
        // normalises. The limiter is off in every default and tilt render, so that path is
        // bit-identical to tilt alone.
        // The == 0.0f test is intentional: spectralTilt is a host-supplied APVTS value
        // where exactly 0.0 means "tilt off / no-op" - not a float-math result.
        // This stays std::pow on purpose: the tilt path is never evaluated at the
        // default, and |tilt·log2(f/1 kHz)| spans up to ~29, i.e. far outside
        // fastExpSmall's |arg| <= 0.7 domain (it would need a range reduction for an
        // unmotivated audio change in a non-default path).
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wfloat-equal"
#endif
        if (p.spectralTilt != 0.0f)
            A *= std::pow (freq * 0.001f, p.spectralTilt);
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

        // Post-tilt, pre-limiter energy: the step-5 compensation's reference (see
        // the ePart accumulation below).
        const float A_preLimit = A;

        // Sine Limiter (level cap, after the tilt, before the step-5 compensation).
        // The depth blend `A_pre * (A_lim/A_pre)^d` interpolates between the measured amplitude
        // (d = 0) and the raw knee output (d = 1); the single global makeup below then restores
        // the total partial energy without re-tilting any band. limiter off -> A_lim ==
        // A_preLimit and the value is unchanged.
        const float A_lim = softLimit (A_preLimit, p.sineLimiterThreshold);
        A = limiterOn && A_preLimit > 0.0f
            ? A_preLimit * std::pow (A_lim / A_preLimit, limDepth)
            : A_lim;

        pkAmp[static_cast<size_t> (j)] = A;

        // The compensation reference energy is the POST-TILT, PRE-LIMITER partial energy
        // (A_preLimit), not the shaped A above. This keeps the step-5 compensation
        // from re-boosting the limiter's intentional reduction while
        // leaving the tilt's normalisation exactly as before: with the limiter off,
        // A_preLimit == the old shaped A, so every default and tilt render is bit-identical
        // to before, and only the limiter's own reduction is now exempt from the re-boost.
        // The spectral gate is also exempt: it multiplies the amplitude target in
        // step 8 and never touches ePart, so the compensation cannot undo the gated reduction.
        ePart += 0.5f * A_preLimit * A_preLimit;

        // total post-limiter energy for the single global makeup
        if (limiterOn)
            limPost += 0.5f * A * A;
    }

    // ONE global makeup: the limiter caps every partial to the same ceiling,
    // and this single scalar restores the TOTAL pre-limiter partial energy
    // (`clamp(sqrt(ePre/ePost), 1, kMakeupMax)`). It cannot reintroduce band structure, because
    // every partial gets the same factor. A single partial is the identity (its own energy is
    // restored); with several partials the quiet ones are lifted and the loud ones stay capped,
    // which is the "compress + makeup" law. Limiter off: the whole block is skipped.
    if (limiterOn)
    {
        const float makeup = (limPost > 0.0f)
            ? std::clamp (std::sqrt (ePart / limPost), 1.0f, kMakeupMax)
            : 1.0f;
        for (int j = 0; j < np; ++j)
            pkAmp[static_cast<size_t> (j)] *= makeup;
    }
}

// Step 5: spectral gate target + energy-matching compensation, smoothed over hops.
//
// The gate law is the SpectralSuite reference's, reproduced exactly in the engine's
// sinusoid-amplitude units (the reference normalises a full-scale sine to magnitude 0.5;
// comparing the amplitude directly makes our thresholds 6 dB lower, documented in
// architecture.md):
//     gate_high    = cutoff^10
//     gate_low     = cutoff * 0.6
//     strong_scale = balance^3
//     weak_scale   = (1 - balance)^4
//     amplitude >= gate_high -> gain = strong_scale
//     amplitude <  gate_low  -> gain = weak_scale
//     otherwise              -> gain = 0            (middle zone: only reachable near cutoff 1)
// At balance 1.0 (the default) strong_scale = 1 and weak_scale = 0: the strong side passes
// at unity and the weak side is fully cut, so cutoff > 0 is a hard spectral cutoff. Lower
// balances fade the strong side down and the weak side up (the crossfade).
// cutoff == 0 is the exact-no-op path: nothing is evaluated and every gain stays 1 (the raw
// formula would give gate_high = 0 and still multiply everything by balance^3).
//
// This step only records the per-peak TARGET (pkGateTarget). Step 8 (updateRotors) applies it
// through a per-slot one-pole (kGateSmearSeconds), so the hard per-frame decision is averaged
// over ~the analysis window: a partial crossing the cut-off fades with a tail instead of
// dying in one hop. The gate deliberately does not modify pkAmp/pkAmpRaw/ePart: the
// compensation below and the envelope lock keep referencing the pre-gate amplitude, so the
// reduction is audible and is not re-normalised.
void SpectralEngine::applySpectralGate (Channel& ch, const float* P, int np, float ePart, const Params& p)
{
    if (p.cutoff > 0.0f)
    {
        const float c = std::clamp (p.cutoff, 0.0f, 1.0f);
        const float b = std::clamp (p.balance, 0.0f, 1.0f);
        const float c2 = c * c, c4 = c2 * c2;
        const float gateHigh = c4 * c4 * c2;             // cutoff^10
        const float gateLow = c * 0.6f;
        const float strong = b * b * b;                  // balance^3
        const float w1 = 1.0f - b, w2 = w1 * w1;
        const float weak = w2 * w2;                      // (1 - balance)^4
        for (int j = 0; j < np; ++j)
        {
            // Decision on the measured, pre-gate amplitude (what the reference gates: the
            // magnitude spectrum). The formant warp/tilt/limiter shape pkAmp, not this.
            const float a = pkAmpRaw[static_cast<size_t> (j)];
            float g;
            if (a >= gateHigh)      g = strong;
            else if (a < gateLow)   g = weak;
            else                    g = 0.0f;
            pkGateTarget[static_cast<size_t> (j)] = g;
        }
    }

    float eFrame = 0.0f;
    // The frame-energy reference keeps the legacy 20 Hz lower bound, so lowering
    // the peak scan's low cut does not change the compensation of a signal without sub-cut
    // content (the golden rows stay bit-identical). Only when a genuinely sub-cut partial was
    // tracked (the lowered scan or the dedicated low path) does the reference widen down to
    // its main lobe, so that partial's own energy is not counted as "missing" and attenuated.
    int frameLo = kFrameLo;
    for (int j = 0; j < np; ++j)
        if (pkLow[static_cast<size_t> (j)] == 0 && pkBin[static_cast<size_t> (j)] < frameLo + 4)
            frameLo = std::min (frameLo, std::max (1, pkBin[static_cast<size_t> (j)] - 3));
    for (int k = frameLo; k <= kHi; ++k) eFrame += P[k];
    eFrame *= 16.0f / (3.0f * static_cast<float> (N) * static_cast<float> (N));

    float compTarget = 1.0f;
    if (ePart > 1.0e-14f)
    {
        // Residual r: the sines make up (1 - r) of the energy the partials do not cover,
        // the noise layer supplies the rest.
        const float wanted = ePart + (1.0f - residual) * (eFrame - ePart);
        const float lo = 0.25f * 0.25f * ePart;
        compTarget = std::clamp (std::sqrt (std::max (wanted, lo) / ePart), 0.25f, 8.0f);
    }

    if (!ch.compInit) { ch.comp = compTarget; ch.compInit = true; }
    else              ch.comp += 0.3f * (compTarget - ch.comp);
}

// Step 6: short-window band energy: pulls partial levels towards the true short-time
// energy. Attenuates pre-/post-echo; boosts only on a detected attack.
//
// The lock's "wet" energy is computed from the UNSHAPED partial amplitudes (pkAmpRaw:
// before the Sine Limiter + Spectral Tilt, and before the spectral gate) scaled by the actual
// output compensation ch.comp; the resulting per-band gain is then applied to the SHAPED
// partials (in updateRotors). The lock therefore compares the reconstructed signal minus the
// intentional artistic gain against the source: limiter/tilt/gate pass through untouched.
// At the default settings unshaped == shaped, so the computed gain is unchanged from before
// and the default reconstruction is bit-identical.
void SpectralEngine::envelopeLock (Channel& ch, double center, int np, const Params& p)
{
    shortBandPower (ch, center, envPsrc.data(), p.interpolation);

    // What the short window would measure from the sines themselves (coherent sum, so the
    // beating between close partials is included - the sines already reproduce it).
    std::fill (swr.begin(), swr.end(), 0.0f);
    std::fill (swi.begin(), swi.end(), 0.0f);
    for (int j = 0; j < np; ++j)
    {
        // A sub-cut low-band line has no coarse envelope band (the lock's bands
        // start at 250 Hz), and its short-window image is not a usable band measurement:
        // skip its swr stamp so it cannot perturb a real band's gain. The rotor renders it at
        // its measured amplitude with the envelope gain 1 (pkBand == -1).
        if (pkLow[static_cast<size_t> (j)]) { pkBand[static_cast<size_t> (j)] = -1; continue; }
        int b = -1;
        const float f = pkFreq[static_cast<size_t> (j)];
        for (int e = 0; e < nEnv; ++e)
            if (f >= envEdgeHz[static_cast<size_t> (e)] && f < envEdgeHz[static_cast<size_t> (e + 1)]) { b = e; break; }
        pkBand[static_cast<size_t> (j)] = b;

        const float x = f / sBinHz;
        const int k0 = static_cast<int> (std::floor (x));
        const float a = 0.25f * static_cast<float> (sN) * pkAmpRaw[static_cast<size_t> (j)] * ch.comp;   // (A/2) * sum(w), unshaped amps + output comp
        const float cr = pkCr[static_cast<size_t> (j)], ci = pkCi[static_cast<size_t> (j)];
#if defined(__AVX2__)
        // The 8-bin Hann-kernel stamp runs 8-wide for interior partials.
        // Each lane repeats hannKernelLut's exact float sequence (fabs, *32, truncate,
        // table lerp, the |d| >= 3.99 zero, the odd-bin sign flip via the sign bit) and the
        // same a*val, w*cr accumulation; the 8 destinations are distinct and partials still
        // accumulate in j order, so the sums are bit-identical.
        if (k0 - 3 >= 1 && k0 + 4 <= sM - 1)
        {
            const __m256i kk = _mm256_setr_epi32 (k0 - 3, k0 - 2, k0 - 1, k0,
                                                  k0 + 1, k0 + 2, k0 + 3, k0 + 4);
            const __m256 dv = _mm256_sub_ps (_mm256_cvtepi32_ps (kk), _mm256_set1_ps (x));
            const __m256 ad = _mm256_andnot_ps (_mm256_set1_ps (-0.0f), dv);
            const __m256 pos = _mm256_mul_ps (ad, _mm256_set1_ps (32.0f));
            const __m256i ii = _mm256_cvttps_epi32 (pos);
            const __m256 fr = _mm256_sub_ps (pos, _mm256_cvtepi32_ps (ii));
            const __m256 l0 = _mm256_i32gather_ps (kernLut.data(), ii, 4);
            const __m256 l1 = _mm256_i32gather_ps (kernLut.data() + 1, ii, 4);
            __m256 val = _mm256_add_ps (_mm256_mul_ps (l0, _mm256_sub_ps (_mm256_set1_ps (1.0f), fr)),
                                        _mm256_mul_ps (l1, fr));
            val = _mm256_andnot_ps (_mm256_cmp_ps (ad, _mm256_set1_ps (3.99f), _CMP_GE_OQ), val);

            __m256 w = _mm256_mul_ps (_mm256_set1_ps (a), val);
            const __m256i odd = _mm256_slli_epi32 (_mm256_and_si256 (kk, _mm256_set1_epi32 (1)), 31);
            w = _mm256_xor_ps (w, _mm256_castsi256_ps (odd));

            float* const rp = swr.data() + (k0 - 3);
            float* const ip = swi.data() + (k0 - 3);
            _mm256_storeu_ps (rp, _mm256_add_ps (_mm256_loadu_ps (rp), _mm256_mul_ps (w, _mm256_set1_ps (cr))));
            _mm256_storeu_ps (ip, _mm256_add_ps (_mm256_loadu_ps (ip), _mm256_mul_ps (w, _mm256_set1_ps (ci))));
        }
        else
#endif
        {
            for (int k = k0 - 3; k <= k0 + 4; ++k)
            {
                if (k < 1 || k > sM - 1) continue;
                float w = a * hannKernelLut (static_cast<float> (k) - x);
                if (k & 1) w = -w;
                swr[static_cast<size_t> (k)] += w * cr;
                swi[static_cast<size_t> (k)] += w * ci;
            }
        }
    }
    {
        const float sScale = 16.0f / (3.0f * static_cast<float> (sN) * static_cast<float> (sN));
        for (int b = 0; b < nEnv; ++b)
        {
            float acc = 0.0f;
            for (int k = envLoBin[static_cast<size_t> (b)]; k < envHiBin[static_cast<size_t> (b)]; ++k)
                acc += swr[static_cast<size_t> (k)] * swr[static_cast<size_t> (k)] + swi[static_cast<size_t> (k)] * swi[static_cast<size_t> (k)];
            envPwet[static_cast<size_t> (b)] = acc * sScale;
        }
    }

    // dB of a power ratio with the lock's dead band applied (0 inside the band).
    auto dead = [] (float v) { const float e = std::fabs (v) - kEnvDeadDb;
                               return (e <= 0.0f) ? 0.0f : std::copysign (e, v); };

    for (int b = 0; b < nEnv; ++b)
    {
        envGain[static_cast<size_t> (b)] = 1.0f;

        const float ps = envPsrc[static_cast<size_t> (b)];
        float& slow = ch.envSlow[static_cast<size_t> (b)];
        const float riseDb = 10.0f * std::log10 ((ps + 1.0e-12f) / (slow + 1.0e-12f));
        slow += 0.25f * (ps - slow);

        const float pw = envPwet[static_cast<size_t> (b)];
        if (! (pw > 1.0e-14f)) continue;

        // Two independent tests before the model's band is attenuated.
        // A per-hop NULL in one band of the source (two near harmonics cancelling inside the
        // 5.3 ms window) makes the source/model power ratio swing by ~10 dB, and the
        // asymmetric law (only overshoot is attenuated; an undershoot needs a detected attack)
        // turned that estimator noise into a net attenuation of steady, rich material. A null
        // is a ONE-hop event while a genuine model overshoot - pre-/post-echo, or a
        // distribution the long window could not resolve (the low FFT sizes) - lasts several
        // hops. So an attenuation is taken only when the overshoot persists
        // (kEnvPersistHops consecutive hops), or when it is deep (> kEnvDeepDb: an echo /
        // artifact the source essentially does not have). The attack boost is unchanged.
        const float dBf = dead (10.0f * std::log10 (std::max (ps, 1.0e-14f) / pw));

        int& below = ch.envBelow[static_cast<size_t> (b)];
        if (dBf < 0.0f) { if (below < kEnvPersistHops) ++below; }
        else            below = 0;

        const bool persist = (below >= kEnvPersistHops) || (dBf < -kEnvDeepDb);
        float dB = (dBf > 0.0f) ? dBf : ((persist ? dBf : 0.0f));

        const float boostAllowed = kEnvMaxBoostDb * std::clamp ((riseDb - kEnvRiseDb) * (1.0f / 3.0f), 0.0f, 1.0f);
        dB = std::clamp (dB, kEnvMinDb, boostAllowed);
        envGain[static_cast<size_t> (b)] = std::pow (10.0f, dB * 0.05f);
    }
}

} // namespace ss
