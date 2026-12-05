// Analysis.cpp
// ----------------------------------------------------------------------------
// SpectralStretch engine: short-window / noise-layer analysis.
// (Split out of the former single-header engine; behaviour unchanged.)
//
//   prepareShortAnalysis()  one-time setup of the short FFT + coarse bands + kernels
//   prepareNoise()          one-time setup of the fine bands + residual overlap-add frame
//   hannKernelLut()         Hann kernel magnitude table (interpolated)
//   shortBandPower()        short-window signal power per coarse band
//   estimateNoiseShape()    noise-floor shape between the partials (fine bands, view)
// subtractSinusoid subtract one partial's complex Hann-lobe spectrum
//   updateNoise()           per-hop measured-residual synthesis (step 9 of the pipeline)
// ----------------------------------------------------------------------------

#include "SpectralEngine.h"

#include <cmath>

namespace ss
{

// Hann window transform magnitude, normalised to 1 at the centre: sinc(d) / (1 - d^2).
// Tabulated for |d| < 4 bins.
float SpectralEngine::hannKernelLut (float d) const noexcept
{
    const float ad = std::fabs (d);
    if (ad >= 3.99f) return 0.0f;
    const float pos = ad * 32.0f;
    const int i = static_cast<int> (pos);
    const float fr = pos - static_cast<float> (i);
    return kernLut[static_cast<size_t> (i)] * (1.0f - fr) + kernLut[static_cast<size_t> (i + 1)] * fr;
}

// Short-window signal power per coarse band (same units as a sinusoid's A^2/2).
void SpectralEngine::shortBandPower (const Channel& ch, double center, float* out, Interp interp)
{
    loadFrameN (ch, center, sN, swin.data(), sframe.data(), interp);
    sfft.forward (sframe.data(), sre.data(), sim.data());
    const float scale = 16.0f / (3.0f * static_cast<float> (sN) * static_cast<float> (sN));
    for (int b = 0; b < nEnv; ++b)
    {
        float acc = 0.0f;
        for (int k = envLoBin[static_cast<size_t> (b)]; k < envHiBin[static_cast<size_t> (b)]; ++k)
            acc += sre[static_cast<size_t> (k)] * sre[static_cast<size_t> (k)] + sim[static_cast<size_t> (k)] * sim[static_cast<size_t> (k)];
        out[b] = acc * scale;
    }
}

// --------------------------------------------------------- noise layer
// Shape of the noise floor between the partials (fine bands), from the long window.
// Uses a low percentile of the non-tonal bins (robust against window sidelobes).
void SpectralEngine::estimateNoiseShape (Channel& ch, int np)
{
    std::fill (tonal.begin(), tonal.end(), static_cast<uint8_t> (0));
    for (int j = 0; j < np; ++j)
    {
        if (pkSlot[static_cast<size_t> (j)] < 0) continue;
        const int k = pkBin[static_cast<size_t> (j)];
        for (int d = -4; d <= 4; ++d)   // main lobe + first sidelobes of the Hann window
            tonal[static_cast<size_t> (std::clamp (k + d, 0, M))] = 1;
    }

    const float invSumW2 = 1.0f / (0.375f * static_cast<float> (N));   // 1 / sum(w^2) for Hann
    const float floorRms = 1.0e-5f;                                   // ~ -100 dBFS gate

    const int nb = static_cast<int> (bandLoBin.size());
    for (int b = 0; b < nb; ++b)
    {
        const int lo = bandLoBin[static_cast<size_t> (b)];
        const int hi = bandHiBin[static_cast<size_t> (b)];
        int cnt = 0;
        for (int k = lo; k < hi; ++k)
            if (!tonal[static_cast<size_t> (k)])
                scoreTmp[static_cast<size_t> (cnt++)] = m2[static_cast<size_t> (k)];

        float rms = 0.0f;
        if (cnt > 0)
        {
            float meanP;
            if (cnt >= 4)
            {
                // 25th percentile of an exponential (noise power) distribution = 0.2877 * mean
                const int q = cnt / 4;
                std::nth_element (scoreTmp.begin(), scoreTmp.begin() + q, scoreTmp.begin() + cnt);
                meanP = scoreTmp[static_cast<size_t> (q)] * 3.4761f;
            }
            else
            {
                const float mn = *std::min_element (scoreTmp.begin(), scoreTmp.begin() + cnt);
                meanP = mn * static_cast<float> (cnt);
            }
            rms = std::sqrt (meanP * invSumW2);
        }
        rms = std::max (0.0f, rms - floorRms);

        float& smoothed = ch.bandRms[static_cast<size_t> (b)];
        if (!ch.noise.live) smoothed = rms;
        else                smoothed += 0.35f * (rms - smoothed);
    }
}

// ------------------------------------------------------ measured residual
// Subtract one measured sinusoid's complex Hann-lobe spectrum from (re, im), a
// spectrum of length n. The partial is A·cos(2π f (t − centre)/fs + φ) windowed by the
// periodic Hann of length n. Its DFT at bin k is
//     X[k] = (A/2)·e^{iφ}·e^{−iπν}·W(ν−k)  +  (A/2)·e^{−iφ}·e^{+iπν}·W(−ν−k),   ν = f·n/fs,
// where W is the exact discrete Hann transform (kernRe/kernIm, built for n in prepareNoise).
// The second term is the negative-frequency image, which only lands in the positive bins for
// partials below ~4 bins (a 60 Hz bass at n = 256). Using the exact complex kernel (not the
// real |sinc| approximation) matters: the continuous-kernel phase error is ~π·d/n at the
// lobe edges, which leaves a −35…−45 dB copy of the partial in the residual.
void SpectralEngine::subtractSinusoid (int n, float freq, float amp, float cr, float ci,
                                       float advSamples, float* specRe, float* specIm) const noexcept
{
    if (!(std::fabs (amp) > 0.0f)) return;

    const float x = freq * static_cast<float> (n) / static_cast<float> (fs);   // bins
    const float a = 0.25f * static_cast<float> (n) * amp;   // (A/2) · W(0), W(0) = n/2

    // P = a · e^{iφ'} · e^{−iπν}, with φ' the phase at the residual frame's centre.
    float s1, c1, s2, c2;
    fastSinCos (kTwoPi * freq * advSamples / static_cast<float> (fs), s1, c1);   // e^{i·advance}
    fastSinCos (kPi * x, s2, c2);                                               // e^{iπν}
    const float c = cr * c1 - ci * s1;      // e^{iφ'} = e^{iφ} · e^{i·advance}
    const float s = cr * s1 + ci * c1;
    const float pre = a * (c * c2 + s * s2);   // a · e^{iφ'} · e^{−iπν}
    const float pim = a * (s * c2 - c * s2);

    const int kMax = n / 2 - 1;
    const int k0 = static_cast<int> (std::floor (x));

    auto kern = [this] (float d, float& wr, float& wi)   // W(d)/(n/2), d = |offset| in bins
    {
        if (d >= 3.99f) { wr = wi = 0.0f; return; }
        const float pos = d * 32.0f;
        const int i = static_cast<int> (pos);
        const float fr = pos - static_cast<float> (i);
        wr = kernRe[static_cast<size_t> (i)] * (1.0f - fr) + kernRe[static_cast<size_t> (i + 1)] * fr;
        wi = kernIm[static_cast<size_t> (i)] * (1.0f - fr) + kernIm[static_cast<size_t> (i + 1)] * fr;
    };

    for (int k = k0 - 3; k <= k0 + 4; ++k)   // main lobe + first sidelobes
    {
        if (k < 1 || k > kMax) continue;
        const float d = x - static_cast<float> (k);
        float wr, wi;
        kern (std::fabs (d), wr, wi);
        if (d < 0.0f) wi = -wi;              // W(−d) = conj(W(d))
        specRe[k] -= pre * wr - pim * wi;
        specIm[k] -= pre * wi + pim * wr;
    }

    // negative-frequency image (conj(P · W(ν+k)))
    if (x < 4.0f)
    {
        const int k0i = static_cast<int> (std::floor (-x));
        for (int k = k0i - 3; k <= k0i + 4; ++k)
        {
            if (k < 1 || k > kMax) continue;
            float wr, wi;
            kern (x + static_cast<float> (k), wr, wi);
            const float qre = pre * wr - pim * wi;
            const float qim = pre * wi + pim * wr;
            specRe[k] -= qre;
            specIm[k] += qim;
        }
    }
}

// The MEASURED residual spectrum for one hop, written into nsRe/nsIm and blended to
// the residual control's energy share (amplitude sqrt(residual)). Split out of updateNoise by
//; made it the layer's single builder again (the only texture layer).
void SpectralEngine::buildMeasuredResidual (Channel& ch, int np, double center, double nCenter,
                                            const Params& p)
{
    const int m = nsN / 2;
    // ---- measured residual spectrum, on the same Hann grid as the overlap-add
    loadFrameN (ch, nCenter, nsN, nsWin.data(), nsFrame.data(), p.interpolation);
    nsFFT.forward (nsFrame.data(), nsRe.data(), nsIm.data());

    // ---- subtract the partials the bank emits (measured freq / amplitude / phase)
    const float advSamples = static_cast<float> (nCenter - center);
    const bool cloneOn = p.cloneAmount > 0.0f;
    const bool blurOn = p.blurAmount > 0.0f;
    const bool anyGhost = cloneOn || blurOn;
    for (int j = 0; j < np; ++j)
    {
        if (pkSlot[static_cast<size_t> (j)] < 0) continue;                // not emitted by the bank
        if (anyGhost && pkGhost[static_cast<size_t> (j)] != 0) continue;   // ghost: not in the input
        // The residual is "what the analysis model does not capture": the measured amplitude
        // (pkAmpMeas: pre-gate and unshaped). The step-5 comp, the envelope lock and the
        // artistic controls are NOT in the model, so they stay deltas on top of the
        // reconstruction (and the comp can never re-boost the residual).
        const float a = pkAmpMeas[static_cast<size_t> (j)];
        subtractSinusoid (nsN, pkFreq[static_cast<size_t> (j)], a,
                          pkCr[static_cast<size_t> (j)], pkCi[static_cast<size_t> (j)], advSamples,
                          nsRe.data(), nsIm.data());
    }
    // ---- the residual follows pitch / formant -------------------
    // The measured residual is synthesised in the ANALYSIS domain, while pitch/formant act
    // on the rotors (step 8) / the step-4 envelope warp. Left unshifted, the layer would be
    // the unshifted input's unmodelled content: with a transform it no longer superposes
    // with the partials (impulse material loses level; the formant never reaches the layer).
    // Pitch: frequency-scale the residual spectrum by the same ratio as the rotors,
    //     Residual'(f) = Residual(f / r_pitch).
    // Formant: the step-4 warp is an AMPLITUDE-envelope warp on the partials (frequencies do
    // NOT move), so the layer gets the same envelope gain at each fixed frequency,
    //     G(f) = Env(f / r_formant) / Env(f),
    // with Env the measured (pkFreq, pkAmpMeas) log-frequency envelope of the model. This
    // moves the residual's envelope with the partials without shifting its frequencies.
    // The r factor inherent in the one-sided resample is removed by 1/sqrt(r) so the frame
    // keeps its energy (a pitch shift is energy-preserving); DC/Nyquist stay zeroed. At
    // pitch = formant = 0 the block is skipped entirely, so the residual>0 untransformed
    // render is bit-identical (and residual=0 never gets here). Refractor is a per-slot
    // seeded detune: it has no global ratio to apply to a broadband layer (the slot detunes
    // average to zero), so the layer is unchanged by it.
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wfloat-equal"
#endif
    // Host-supplied APVTS values where exactly 0.0 means "transform off / no-op".
    const bool pitchOn = (p.pitchSemis != 0.0f);
    const bool formantOn = (p.formantSemis != 0.0f);
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
    if (pitchOn)
    {
        const float r = std::exp2 (p.pitchSemis * (1.0f / 12.0f));
        const float invR = 1.0f / r;
        const float eScale = 1.0f / std::sqrt (r);
        nsTmpRe[0] = nsTmpIm[0] = 0.0f;
        for (int k = 1; k < m; ++k)
        {
            const float pos = static_cast<float> (k) * invR;   // source bin k / r
            if (pos >= static_cast<float> (m)) { nsTmpRe[static_cast<size_t> (k)] = nsTmpIm[static_cast<size_t> (k)] = 0.0f; continue; }
            const int i0 = static_cast<int> (pos);
            const float t = pos - static_cast<float> (i0);
            const int i1 = std::min (i0 + 1, m);
            nsTmpRe[static_cast<size_t> (k)] = (nsRe[static_cast<size_t> (i0)] * (1.0f - t) + nsRe[static_cast<size_t> (i1)] * t) * eScale;
            nsTmpIm[static_cast<size_t> (k)] = (nsIm[static_cast<size_t> (i0)] * (1.0f - t) + nsIm[static_cast<size_t> (i1)] * t) * eScale;
        }
        std::copy (nsTmpRe.begin(), nsTmpRe.begin() + m, nsRe.begin());
        std::copy (nsTmpIm.begin(), nsTmpIm.begin() + m, nsIm.begin());
    }
    if (formantOn)
    {
        const int ne = buildModelEnvelope (np);   // measured model envelope
        if (ne > 0)
        {
            const float rf = std::exp2 (p.formantSemis * (1.0f / 12.0f));
            const float binHzNs = static_cast<float> (fs / static_cast<double> (nsN));
            for (int k = 1; k < m; ++k)
            {
                const float f = static_cast<float> (k) * binHzNs;
                const float e0 = modelEnvelopeAt (f, ne);
                if (e0 <= 1.0e-20f) continue;
                const float g = std::clamp (modelEnvelopeAt (f / rf, ne) / e0, 1.0e-3f, 1.0e3f);
                nsRe[static_cast<size_t> (k)] *= g;
                nsIm[static_cast<size_t> (k)] *= g;
            }
        }
    }

    // ---- energy match: keep the wet level at the source's ---------------------
    // The transformed layer must carry the same share of the source's energy as the measured
    // residual did before the transform. The step-5 split makes the sines carry
    // (1 - residual) of the gap at residual < 1; the layer carries the rest, so the layer's
    // PRE-blend energy target is `eSrc - eModel` (the short-frame source energy minus the
    // sines' intrinsic, un-compensated energy). This keeps the total at the source energy
    // even at residual 1 (where the step-5 comp is a no-op) and absorbs the short-frame vs
    // long-window model mismatch on transients. Only active with a transform, so every
    // untransformed residual render (and residual = 0) is bit-identical.
    if (pitchOn || formantOn)
    {
        const bool cloneOnN = p.cloneAmount > 0.0f;
        double eModel = 0.0;
        for (int j = 0; j < np; ++j)
        {
            if (pkSlot[static_cast<size_t> (j)] < 0) continue;                 // not emitted
            // Only CLONE ghosts are extra energy (not in the input). Blur ghosts are
            // part of the source's redistributed power, so they ARE in eModel.
            if (cloneOnN && pkGhost[static_cast<size_t> (j)] == 1) continue;
            const int eb = pkBand[static_cast<size_t> (j)];
            const double a = static_cast<double> (pkAmp[static_cast<size_t> (j)])
                             * (eb >= 0 ? envGain[static_cast<size_t> (eb)] : 1.0f);
            eModel += 0.5 * a * a;
        }
        double eSrc = 0.0;
        for (int i = 0; i < nsN; ++i)
            eSrc += static_cast<double> (nsFrame[static_cast<size_t> (i)]) * nsFrame[static_cast<size_t> (i)];
        eSrc /= 0.375 * static_cast<double> (nsN);   // unwindowed short-frame mean-square
        double eSpec = 0.0;
        for (int k = 1; k < m; ++k)
            eSpec += 2.0 * (static_cast<double> (nsRe[static_cast<size_t> (k)]) * nsRe[static_cast<size_t> (k)]
                          + static_cast<double> (nsIm[static_cast<size_t> (k)]) * nsIm[static_cast<size_t> (k)]);
        const double eRes = eSpec / (static_cast<double> (nsN) * 0.375 * static_cast<double> (nsN));
        const double target = std::max (eSrc - eModel, 0.0);
        if (eRes > 1.0e-18)
        {
            const double ratio = target / eRes;
            const float g = static_cast<float> (std::clamp (std::sqrt (ratio), 0.0, 4.0));
            for (int k = 1; k < m; ++k)
            {
                nsRe[static_cast<size_t> (k)] *= g;
                nsIm[static_cast<size_t> (k)] *= g;
            }
        }
    }

    // ---- the same spectral gate on the residual / noise layer ---------------
    // The reference gates EVERY bin, the noise floor included, with the same strong/weak/
    // middle law. The measured residual's bins are gated by their own magnitude, converted to
    // the engine's sinusoid-amplitude units (a Hann-windowed sine of amplitude A has
    // |X| = A·nsN/4 at its peak bin). This makes the layer follow the sine gate: it closes
    // the noise floor when the gate is on and cannot re-add the gated content. The residual
    // OLA (hop = N/32 over an nsN frame) already averages the per-bin decision over the
    // window, so the layer is smeared by construction. Applied AFTER the step-12 transform /
    // energy match (which would otherwise undo it); cutoff == 0 skips it (exact no-op).
    // The same law is used, so balance 1.0 (the default) fully cuts the weak bins (hard cut).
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
        const float ampScale = 4.0f / static_cast<float> (nsN);
        for (int k = 1; k < m; ++k)
        {
            const float rr = nsRe[static_cast<size_t> (k)], ri = nsIm[static_cast<size_t> (k)];
            const float a = std::sqrt (rr * rr + ri * ri) * ampScale;
            float g;
            if (a >= gateHigh)      g = strong;
            else if (a < gateLow)   g = weak;
            else                    g = 0.0f;
            nsRe[static_cast<size_t> (k)] = rr * g;
            nsIm[static_cast<size_t> (k)] = ri * g;
        }
    }

    // DC / Nyquist are not reconstructed: the long-window amplitude/phase measurement is
    // too biased near DC for the model to cancel them, and the legacy layer zeroed them too.
    nsRe[0] = nsIm[0] = 0.0f;
    nsRe[static_cast<size_t> (nsN / 2)] = nsIm[static_cast<size_t> (nsN / 2)] = 0.0f;

    // blend: `residual` scales the layer's ENERGY (amplitude = sqrt(residual)), matching the
    // step-5 split (the sines keep 1 - residual of the unmodelled energy, the layer adds
    // residual of it), then inverse FFT.
    const float scale = std::sqrt (residual);
    for (int k = 1; k < m; ++k)
    {
        nsRe[static_cast<size_t> (k)] *= scale;
        nsIm[static_cast<size_t> (k)] *= scale;
    }
}

// Step 9: the residual layer (measured/correlated residual).
//
// The legacy layer synthesised a *random-phase* spectrum from a per-band noise-floor
// estimate. Random phase can only add an UNcorrelated copy of the true residual, which
// doubles the error energy and measurably LOWERED wet-vs-dry SNR at every bank size
// (tests/data/prog-amen-8a.wav, bank 512: 9.3 -> 5.9 dB at residual 100%). The layer now
// carries the MEASURED residual:
//
//     residual frame = input short frame (length nsN, centred on nCenter)
//                    − the complex spectrum of the partials the sine bank emits
//
// Both are on the same periodic-Hann grid, so the subtraction is exact sample by sample.
// The inverse FFT is therefore the true unmodelled content of that frame *with the input's
// phase*, and the Hann overlap-add (>= 4x, hop = N/32, sum(w^2) = 3/8·nsN/hop) reconstructs
// it: partials + layer reproduce the input, so the residual cancels the model error instead
// of doubling it.
//
// The model amplitudes are the measured, PRE-gate values (pkAmpMeas), not the shaped ones:
// the residual is "what the analysis model does not capture", so the artistic controls
// (spectral gate, tilt, sine limiter, formant, envelope lock, comp) stay as deltas on
// top of a fully reconstructed signal instead of being undone by the layer. The spectral
// gate's own reduction is applied to the layer too, per bin (step 9's gate block below), so
// the layer cannot re-add the content the sine gate removes. Clone ghosts are NOT
// subtracted (they are not in the input; the layer must not cancel them).
//
// `residual` blends the layer (0 = exact no-op, the early return below; 1 = full measured
// residual). The frame length is the existing synthesis grid nsN = max(128, nextPow2(4·hop)):
// >= 4x Hann overlap at every FFT size, and ~the short analysis window at the Auto sizes
// (both ~5.3 ms), so the residual is measured at nearly the lock's time resolution. When an
// explicit FFT size makes nsN differ from sN the residual uses the nsN window (documented
// approximation: same short scale, a factor <= 2 coarser/finer).
void SpectralEngine::updateNoise (Channel& ch, int np, double center, double nCenter, const Params& p)
{
    auto& nz = ch.noise;
    const int ringHops = nsN / hop + 2;

    // residual 0 is the exact-no-op path: let the frames already queued play out, then switch
    // off. It is the only path that can switch the layer off: nothing else writes it.
    if (residual <= 0.0f)
    {
        if (nz.live && ++nz.fadeHops >= ringHops)
            nz.clear();
        return;
    }

    nz.live = true;
    nz.fadeHops = 0;

    // The smoothed noise-floor shape still feeds the spectrum view's residual meter; it no
    // longer drives the synthesis.
    estimateNoiseShape (ch, np);

    buildMeasuredResidual (ch, np, center, nCenter, p);

    nsFFT.inverse (nsRe.data(), nsIm.data(), nsOut.data());

    // Hann overlap-add, normalised by the sum of squared overlapping windows (3/8 · nsN/hop)
    const float olaGain = 1.0f / (0.375f * static_cast<float> (nsN) / static_cast<float> (hop));
    const int64_t start = outCount;
    for (int i = 0; i < nsN; ++i)
        nz.ring[static_cast<size_t> ((start + i) & nz.mask)]
            += nsOut[static_cast<size_t> (i)] * nsWin[static_cast<size_t> (i)] * olaGain;
}

// The measured model envelope: (pkFreq, pkAmpMeas) of every peak that the bank
// emits, i.e. the pre-gate, unshaped amplitude at the partial's own frequency. Returns the
// number of entries (ghost slots have pkAmpMeas == 0 and are skipped).
int SpectralEngine::buildModelEnvelope (int np) noexcept
{
    int ne = 0;
    for (int j = 0; j < np; ++j)
    {
        if (pkAmpMeas[static_cast<size_t> (j)] > 0.0f)
        {
            envFreq[static_cast<size_t> (ne)] = pkFreq[static_cast<size_t> (j)];
            envAmp[static_cast<size_t> (ne)] = pkAmpMeas[static_cast<size_t> (j)];
            ++ne;
        }
    }
    return ne;
}

// The envelope at f: piecewise-linear in log frequency, flat-extrapolated outside
// the measured range. pkFreq is ascending, so this is a pure lookup.
float SpectralEngine::modelEnvelopeAt (float f, int ne) const noexcept
{
    if (f <= envFreq[0]) return envAmp[0];
    if (f >= envFreq[static_cast<size_t> (ne - 1)]) return envAmp[static_cast<size_t> (ne - 1)];
    const float* it = std::lower_bound (envFreq.data(), envFreq.data() + ne, f);
    const int i1 = static_cast<int> (it - envFreq.data());
    const int i0 = std::max (i1 - 1, 0);
    const float lf = fastLog (f);
    const float l0 = fastLog (envFreq[static_cast<size_t> (i0)]);
    const float l1 = fastLog (envFreq[static_cast<size_t> (i1)]);
    const float t = (lf - l0) / std::max (l1 - l0, 1.0e-30f);
    return envAmp[static_cast<size_t> (i0)] + t * (envAmp[static_cast<size_t> (i1)] - envAmp[static_cast<size_t> (i0)]);
}

// ------------------------------------------------------- one-time setup
void SpectralEngine::prepareShortAnalysis()
{
    int so = 7;
    while (so < 11 && (1 << so) < static_cast<int> (std::lround (fs * kShortSeconds))) ++so;
    sN = 1 << so;
    sM = sN / 2;
    sfft.init (so);
    sBinHz = static_cast<float> (fs / sN);
    swin.resize (static_cast<size_t> (sN));
    for (int i = 0; i < sN; ++i)
        swin[static_cast<size_t> (i)] = 0.5f * (1.0f - std::cos (kTwoPi * static_cast<float> (i) / static_cast<float> (sN)));
    sframe.assign (static_cast<size_t> (sN), 0.0f);
    sre.assign (static_cast<size_t> (sM + 2), 0.0f);
    sim.assign (static_cast<size_t> (sM + 2), 0.0f);

    // coarse bands (~half octave, at least two short-FFT bins wide), starting at 250 Hz
    envEdgeHz.clear(); envLoBin.clear(); envHiBin.clear();
    const double top = 0.49 * fs;
    double f = 250.0;
    envEdgeHz.push_back (static_cast<float> (f));
    while (f < top)
    {
        f = std::max (f * 1.41, f + 2.0 * static_cast<double> (sBinHz));
        envEdgeHz.push_back (static_cast<float> (std::min (f, top)));
    }
    for (size_t b = 0; b + 1 < envEdgeHz.size(); ++b)
    {
        const int lo = std::clamp (static_cast<int> (std::ceil (static_cast<double> (envEdgeHz[b]) / static_cast<double> (sBinHz))), 1, sM - 1);
        const int hi = std::clamp (static_cast<int> (std::ceil (static_cast<double> (envEdgeHz[b + 1]) / static_cast<double> (sBinHz))), lo + 1, sM);
        envLoBin.push_back (lo);
        envHiBin.push_back (hi);
    }
    nEnv = static_cast<int> (envLoBin.size());
    const size_t ne = static_cast<size_t> (nEnv + 1);
    envPsrc.assign (ne, 0.0f);
    envPwet.assign (ne, 0.0f);
    envGain.assign (ne, 1.0f);

    kernLut.assign (4 * 32 + 2, 0.0f);
    for (size_t i = 0; i < kernLut.size(); ++i)
    {
        const double d = static_cast<double> (i) / 32.0;
        double w;
        if (d < 1.0e-9) w = 1.0;
        else if (std::fabs (1.0 - d * d) < 1.0e-6) w = 0.5;
        else w = std::sin (3.14159265358979323846 * d) / (3.14159265358979323846 * d * (1.0 - d * d));
        kernLut[i] = static_cast<float> (w);
    }
    swr.assign (static_cast<size_t> (sM + 2), 0.0f);
    swi.assign (static_cast<size_t> (sM + 2), 0.0f);
}

void SpectralEngine::prepareNoise()
{
    // fine noise-shape bands (log spaced, >= 2 long-FFT bins wide), from 40 Hz
    bandLoBin.clear(); bandHiBin.clear(); bandLoHz.clear(); bandHiHz.clear();
    const double fTop = std::min (0.49 * fs, 0.5 * fs - 1.0);
    double f = 40.0;
    std::vector<double> edges { f };
    while (f < fTop && edges.size() < 96)
    {
        f = std::max (f * 1.105, f + 2.0 * static_cast<double> (binHz));
        edges.push_back (std::min (f, fTop));
        if (f >= fTop) break;
    }
    for (size_t b = 0; b + 1 < edges.size(); ++b)
    {
        const double lo = edges[b], hi = edges[b + 1];
        const int loBin = std::clamp (static_cast<int> (std::floor (lo / static_cast<double> (binHz))), 1, M - 1);
        const int hiBin = std::clamp (static_cast<int> (std::ceil (hi / static_cast<double> (binHz))), loBin + 1, M);
        bandLoHz.push_back (static_cast<float> (lo));
        bandHiHz.push_back (static_cast<float> (hi));
        bandLoBin.push_back (loBin);
        bandHiBin.push_back (hiBin);
    }

    // Residual analysis/synthesis frame: 4 hops, Hann window, >= 4x overlap. The measured
    // residual (updateNoise) is analysed and overlap-added on this grid.
    nsN = std::max (128, nextPow2 (4 * hop));
    int nso = 0;
    while ((1 << nso) < nsN) ++nso;
    nsFFT.init (nso);
    nsWin.resize (static_cast<size_t> (nsN));
    for (int i = 0; i < nsN; ++i)   // Hann window / sqrt(sum of squared overlapping windows = 1.5)
        nsWin[static_cast<size_t> (i)] = 0.5f * (1.0f - std::cos (kTwoPi * static_cast<float> (i) / static_cast<float> (nsN)));
    nsFrame.assign (static_cast<size_t> (nsN), 0.0f);
    nsRe.assign (static_cast<size_t> (nsN / 2 + 1), 0.0f);
    nsIm.assign (static_cast<size_t> (nsN / 2 + 1), 0.0f);
    nsTmpRe.assign (static_cast<size_t> (nsN / 2 + 1), 0.0f);
    nsTmpIm.assign (static_cast<size_t> (nsN / 2 + 1), 0.0f);
    nsOut.assign (static_cast<size_t> (nsN), 0.0f);
    envFreq.assign (static_cast<size_t> (kMaxPartials), 0.0f);
    envAmp.assign (static_cast<size_t> (kMaxPartials), 0.0f);

    // Exact discrete periodic-Hann transform W(d) = sum_i w[i] e^{i2πdi/nsN}, normalised by
    // W(0) = nsN/2, tabulated for |d| in [0,4). The residual model subtracts each partial's
    // complex lobe with it (subtractSinusoid); the magnitude-only hannKernelLut is too coarse
    // in phase near the lobe edges (-35..-45 dB leftovers, worst for low partials).
    kernRe.assign (4 * 32 + 2, 0.0f);
    kernIm.assign (4 * 32 + 2, 0.0f);
    {
        const double dn = static_cast<double> (nsN);
        auto S = [dn] (double xx, double& sr, double& si)
        {
            const double mag = (std::fabs (xx) < 1.0e-9) ? dn
                             : std::sin (kPiDouble * xx) / std::sin (kPiDouble * xx / dn);
            const double ph = kPiDouble * xx * (dn - 1.0) / dn;
            sr = mag * std::cos (ph);
            si = mag * std::sin (ph);
        };
        for (size_t i = 0; i < kernRe.size(); ++i)
        {
            const double d = static_cast<double> (i) / 32.0;
            double r0, i0, rp1, ip1, rm1, im1;
            S (d, r0, i0); S (d + 1.0, rp1, ip1); S (d - 1.0, rm1, im1);
            const double inv = 2.0 / dn;   // 1/W(0) = 2/nsN
            kernRe[i] = static_cast<float> ((0.5 * r0 - 0.25 * rp1 - 0.25 * rm1) * inv);
            kernIm[i] = static_cast<float> ((0.5 * i0 - 0.25 * ip1 - 0.25 * im1) * inv);
        }
    }

    ringSize = nextPow2 (8 * static_cast<int64_t> (hop) + static_cast<int64_t> (nsN));
}

} // namespace ss
