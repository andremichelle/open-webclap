// ClosePairFit.cpp
// ----------------------------------------------------------------------------
// Exact periodic-Hann response table and the two-line least-squares fit used by
// the long-window close-pair resolver. See ClosePairFit.h / ClosePair.cpp.
// ----------------------------------------------------------------------------

#include "SpectralEngine.h"
#include "ClosePairFit.h"

#include <algorithm>
#include <cmath>

namespace ss
{
namespace closefit
{

namespace
{
    // Sp(d) = sum_n e^{+i 2 pi d n / N} (the analysis-sum convention). Magnitude/phase form
    // with the exact discrete denominator, so W(d) is the periodic-Hann transform at an
    // arbitrary, non-integer offset d in bins.
    inline void hannSPlus (double d, double n, double& re, double& im)
    {
        if (std::fabs (d) < 1.0e-12) { re = n; im = 0.0; return; }
        const double mag = std::sin (kPiDouble * d) / std::sin (kPiDouble * d / n);
        const double ph = kPiDouble * d * (n - 1.0) / n;
        re = mag * std::cos (ph);
        im = mag * std::sin (ph);
    }

    // W(d) = sum_n w[n] e^{+i 2 pi d n / N} for w[n] = 0.5 (1 - cos(2 pi n / N)).
    // At d = 0 this is N/2 (the engine's coherent-gain convention).
    inline void hannWPlus (double d, double n, double& re, double& im)
    {
        double a0r, a0i, apr, api, amr, ami;
        hannSPlus (d, n, a0r, a0i);
        hannSPlus (d + 1.0, n, apr, api);
        hannSPlus (d - 1.0, n, amr, ami);
        re = 0.5 * a0r - 0.25 * apr - 0.25 * amr;
        im = 0.5 * a0i - 0.25 * api - 0.25 * ami;
    }

    inline void wLookup (const std::vector<float>& wr, const std::vector<float>& wi,
                         int half, float step, float d, float& re, float& im)
    {
        const float pos = d / step + static_cast<float> (half);
        const int n = static_cast<int> (wr.size());
        if (! (pos > 0.0f) || ! (pos < static_cast<float> (n - 1)))
        {
            // The table spans every offset the fit window can reach for a merged pair.
            // Beyond it the response is a low sidelobe: clamp.
            const int i = pos <= 0.0f ? 0 : n - 1;
            re = wr[static_cast<size_t> (i)];
            im = wi[static_cast<size_t> (i)];
            return;
        }
        const int i = static_cast<int> (pos);
        const float t = pos - static_cast<float> (i);
        re = wr[static_cast<size_t> (i)] * (1.0f - t) + wr[static_cast<size_t> (i + 1)] * t;
        im = wi[static_cast<size_t> (i)] * (1.0f - t) + wi[static_cast<size_t> (i + 1)] * t;
    }
} // namespace

void buildHannTable (std::vector<float>& wr, std::vector<float>& wi, int windowN,
                     int half, float stepBins)
{
    const int count = 2 * half + 1;
    wr.assign (static_cast<size_t> (count), 0.0f);
    wi.assign (static_cast<size_t> (count), 0.0f);
    const double n = static_cast<double> (windowN);
    for (int i = 0; i < count; ++i)
    {
        const double d = static_cast<double> (i - half) * static_cast<double> (stepBins);
        double er, ei;
        hannWPlus (d, n, er, ei);
        wr[static_cast<size_t> (i)] = static_cast<float> (er);
        wi[static_cast<size_t> (i)] = static_cast<float> (ei);
    }
}

bool twoLineFit (const std::vector<float>& wr, const std::vector<float>& wi, int half,
                 float stepBins, float binLow, const std::vector<float>& re,
                 const std::vector<float>& im, int klo, int khi, float minSepHz,
                 float seed0, float seed1, float fMain, Fit& out, bool fixedFreq)
{
    if (khi - klo < 4) return false;
    if (seed1 < seed0) std::swap (seed0, seed1);
    if (fixedFreq && ! (seed1 - seed0 >= minSepHz)) return false;

    float f1 = seed0, f2 = seed1;
    float gridHz = 0.6f * binLow;

    auto eval = [&] (float g1, float g2, float& c1r, float& c1i, float& c2r, float& c2i)
    {
        double a = 0.0, d = 0.0, br = 0.0, bi = 0.0, z1r = 0.0, z1i = 0.0, z2r = 0.0, z2i = 0.0;
        for (int k = klo; k <= khi; ++k)
        {
            const size_t sk = static_cast<size_t> (k);
            float w1r, w1i, w2r, w2i;
            wLookup (wr, wi, half, stepBins, g1 / binLow - static_cast<float> (k), w1r, w1i);
            wLookup (wr, wi, half, stepBins, g2 / binLow - static_cast<float> (k), w2r, w2i);
            const float xr = re[sk], xi = im[sk];
            a += static_cast<double> (w1r) * w1r + static_cast<double> (w1i) * w1i;
            d += static_cast<double> (w2r) * w2r + static_cast<double> (w2i) * w2i;
            br += static_cast<double> (w1r) * w2r + static_cast<double> (w1i) * w2i;
            bi += static_cast<double> (w1r) * w2i - static_cast<double> (w1i) * w2r;
            z1r += static_cast<double> (w1r) * xr + static_cast<double> (w1i) * xi;
            z1i += static_cast<double> (w1r) * xi - static_cast<double> (w1i) * xr;
            z2r += static_cast<double> (w2r) * xr + static_cast<double> (w2i) * xi;
            z2i += static_cast<double> (w2r) * xi - static_cast<double> (w2i) * xr;
        }
        const double det = a * d - (br * br + bi * bi);
        if (! (det > 1.0e-30) || ! (a > 0.0) || ! (d > 0.0)) return -1.0;
        // c = G^-1 z ; G = [[a, b], [conj(b), d]]
        const double c1r0 = (d * z1r - (br * z2r - bi * z2i)) / det;
        const double c1i0 = (d * z1i - (br * z2i + bi * z2r)) / det;
        const double c2r0 = (a * z2r - (br * z1r + bi * z1i)) / det;
        const double c2i0 = (a * z2i - (br * z1i - bi * z1r)) / det;
        c1r = static_cast<float> (c1r0); c1i = static_cast<float> (c1i0);
        c2r = static_cast<float> (c2r0); c2i = static_cast<float> (c2i0);
        // Q = z^H G^-1 z (real)
        return (d * (z1r * z1r + z1i * z1i) + a * (z2r * z2r + z2i * z2i)
                - 2.0 * (br * (z1r * z2r + z1i * z2i) + bi * (z1i * z2r - z1r * z2i))) / det;
    };

    for (int it = 0; it < (fixedFreq ? 0 : 6); ++it)
    {
        double iterBest = -1.0;
        float i1 = f1, i2 = f2;
        for (int a = -2; a <= 2; ++a)
            for (int b = -2; b <= 2; ++b)
            {
                const float g1 = f1 + static_cast<float> (a) * gridHz;
                const float g2 = f2 + static_cast<float> (b) * gridHz;
                if (! (g2 - g1 >= minSepHz)) continue;
                float c1r, c1i, c2r, c2i;
                const double q = eval (g1, g2, c1r, c1i, c2r, c2i);
                if (q > iterBest) { iterBest = q; i1 = g1; i2 = g2; }
            }
        if (! (iterBest > 0.0)) return false;
        f1 = i1; f2 = i2;
        gridHz *= 0.4f;
    }

    float c1r, c1i, c2r, c2i;
    out.q = eval (f1, f2, c1r, c1i, c2r, c2i);
    if (! (out.q > 0.0)) return false;
    out.hz[0] = f1; out.hz[1] = f2;
    out.amp[0] = 2.0f * std::sqrt (c1r * c1r + c1i * c1i);
    out.amp[1] = 2.0f * std::sqrt (c2r * c2r + c2i * c2i);
    out.ph[0] = std::atan2 (c1i, c1r);
    out.ph[1] = std::atan2 (c2i, c2r);

    // One-line reference at the merged main-frame frequency, over the same bins.
    double a1 = 0.0, zr = 0.0, zi = 0.0, tot = 0.0;
    for (int k = klo; k <= khi; ++k)
    {
        const size_t sk = static_cast<size_t> (k);
        float wr0, wi0;
        wLookup (wr, wi, half, stepBins, fMain / binLow - static_cast<float> (k), wr0, wi0);
        const float xr = re[sk], xi = im[sk];
        a1 += static_cast<double> (wr0) * wr0 + static_cast<double> (wi0) * wi0;
        zr += static_cast<double> (wr0) * xr + static_cast<double> (wi0) * xi;
        zi += static_cast<double> (wr0) * xi - static_cast<double> (wi0) * xr;
        tot += static_cast<double> (xr) * xr + static_cast<double> (xi) * xi;
    }
    out.q1 = a1 > 1.0e-30 ? (zr * zr + zi * zi) / a1 : 0.0;
    out.total = tot;
    return std::isfinite (f1) && std::isfinite (f2);
}

void linePhase (const std::vector<float>& frame, float hz, double fs, int n,
                float& cr, float& ci)
{
    double zr = 0.0, zi = 0.0;
    float ang = 0.0f;
    const float step = static_cast<float> (kTwoPi * static_cast<double> (hz) / fs);
    for (int i = 0; i < n; ++i)
    {
        float s, c;
        fastSinCos (ang, s, c);
        zr += static_cast<double> (frame[static_cast<size_t> (i)]) * c;
        zi -= static_cast<double> (frame[static_cast<size_t> (i)]) * s;
        ang += step;
        if (ang > kTwoPi) ang -= kTwoPi;
    }
    if (! (zr != 0.0 || zi != 0.0)) { cr = 1.0f; ci = 0.0f; return; }
    const double phi0 = std::atan2 (zi, zr);
    const double phiC = phi0 + kPiDouble * static_cast<double> (hz) * static_cast<double> (n) / fs;
    float s, c;
    fastSinCos (static_cast<float> (phiC), s, c);
    cr = c; ci = s;
}

void hannW2 (double d, double windowN, double& re, double& im)
{
    double s[5][2];
    for (int q = 0; q < 5; ++q) hannSPlus (d + static_cast<double> (q - 2), windowN, s[q][0], s[q][1]);
    re = 0.375 * s[2][0] - 0.25 * (s[1][0] + s[3][0]) + 0.0625 * (s[0][0] + s[4][0]);
    im = 0.375 * s[2][1] - 0.25 * (s[1][1] + s[3][1]) + 0.0625 * (s[0][1] + s[4][1]);
}

} // namespace closefit
} // namespace ss
