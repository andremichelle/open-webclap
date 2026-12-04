#pragma once

// SpectralMath.h
// ----------------------------------------------------------------------------
// Shared math helpers and a small real FFT for the SpectralStretch engine.
// Plain C++17, no JUCE dependency (so it can be unit-tested on its own).
// ----------------------------------------------------------------------------

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#if defined(__AVX2__)
 #include <immintrin.h>
#endif

namespace ss
{

constexpr float kPi    = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;

// Double-precision pi for the exact Hann/leakage kernels. M_PI is not part of
// standard C++ and MSVC only exposes it with _USE_MATH_DEFINES; this constant has the
// identical value (0x400921FB54442D18) so the kernels and every render are unchanged.
// The engine and the test tool use it instead of M_PI.
constexpr double kPiDouble = 3.14159265358979323846;

// ============================================================================
// Small math helpers
// ============================================================================

// Cephes-style single precision sin/cos (abs error ~1e-7 for |x| < ~100).
inline void fastSinCos (float x, float& s, float& c) noexcept
{
    float sinSign = 1.0f;
    float cosSign = 1.0f;

    if (x < 0.0f) { x = -x; sinSign = -1.0f; }

    int j = static_cast<int> (1.27323954473516f * x);   // x / (pi/4)
    float y = static_cast<float> (j);

    if (j & 1) { ++j; y += 1.0f; }
    j &= 7;

    if (j > 3) { j -= 4; sinSign = -sinSign; cosSign = -cosSign; }
    if (j > 1) cosSign = -cosSign;

    x = ((x - y * 0.78515625f) - y * 2.4187564849853515625e-4f) - y * 3.77489497744594108e-8f;
    const float z = x * x;

    const float ys = (((-1.9515295891e-4f * z + 8.3321608736e-3f) * z - 1.6666654611e-1f) * z * x) + x;
    const float yc = ((2.443315711809948e-5f * z - 1.388731625493765e-3f) * z + 4.166664568298827e-2f) * z * z
                     - 0.5f * z + 1.0f;

    if (j == 1 || j == 2) { s = yc * sinSign; c = ys * cosSign; }
    else                  { s = ys * sinSign; c = yc * cosSign; }
}

// atan2 approximation, max abs error ~1e-5 rad.
inline float fastAtan2 (float y, float x) noexcept
{
    const float ax = std::fabs (x), ay = std::fabs (y);
    const float mx = std::max (ax, ay), mn = std::min (ax, ay);
    if (mx <= 1.0e-30f) return 0.0f;

    const float a = mn / mx;
    const float s = a * a;
    float r = ((((-0.0117212f * s + 0.05265332f) * s - 0.11643287f) * s + 0.19354346f) * s - 0.33262347f) * s + 0.99997726f;
    r *= a;

    if (ay > ax) r = 1.57079632679f - r;
    if (x < 0.0f) r = kPi - r;
    if (y < 0.0f) r = -r;
    return r;
}

#if defined(__AVX2__)
// 8-wide fastSinCos / fastAtan2. Each lane executes EXACTLY the scalar
// operation sequence (same IEEE mul/add/div rounding, no FMA, the branch signs become
// lane masks), so the output is bit-identical to the scalar helpers. Used by updateRotors,
// which calls them once per peak per hop.
inline void fastSinCos8 (const float* xin, float* sout, float* cout) noexcept
{
    const __m256 xv = _mm256_loadu_ps (xin);
    const __m256 signBit = _mm256_set1_ps (-0.0f);
    const __m256 oneV = _mm256_set1_ps (1.0f);

    // scalar: if (x < 0) { x = -x; sinSign = -1; }
    const __m256 negMask = _mm256_cmp_ps (xv, _mm256_setzero_ps(), _CMP_LT_OQ);
    __m256 x = _mm256_andnot_ps (signBit, xv);
    __m256 sinSign = _mm256_blendv_ps (oneV, _mm256_sub_ps (_mm256_setzero_ps(), oneV), negMask);
    __m256 cosSign = oneV;

    __m256i j = _mm256_cvttps_epi32 (_mm256_mul_ps (x, _mm256_set1_ps (1.27323954473516f)));
    __m256 y = _mm256_cvtepi32_ps (j);

    // if (j & 1) { ++j; y += 1; }
    const __m256i odd = _mm256_and_si256 (j, _mm256_set1_epi32 (1));
    j = _mm256_add_epi32 (j, odd);
    y = _mm256_add_ps (y, _mm256_cvtepi32_ps (odd));
    j = _mm256_and_si256 (j, _mm256_set1_epi32 (7));

    // if (j > 3) { j -= 4; sinSign = -sinSign; cosSign = -cosSign; }
    const __m256 gt3 = _mm256_castsi256_ps (_mm256_cmpgt_epi32 (j, _mm256_set1_epi32 (3)));
    j = _mm256_sub_epi32 (j, _mm256_and_si256 (_mm256_castps_si256 (gt3), _mm256_set1_epi32 (4)));
    sinSign = _mm256_xor_ps (sinSign, _mm256_and_ps (gt3, signBit));
    cosSign = _mm256_xor_ps (cosSign, _mm256_and_ps (gt3, signBit));

    // if (j > 1) cosSign = -cosSign;
    const __m256 gt1 = _mm256_castsi256_ps (_mm256_cmpgt_epi32 (j, _mm256_set1_epi32 (1)));
    cosSign = _mm256_xor_ps (cosSign, _mm256_and_ps (gt1, signBit));

    x = _mm256_sub_ps (x, _mm256_mul_ps (y, _mm256_set1_ps (0.78515625f)));
    x = _mm256_sub_ps (x, _mm256_mul_ps (y, _mm256_set1_ps (2.4187564849853515625e-4f)));
    x = _mm256_sub_ps (x, _mm256_mul_ps (y, _mm256_set1_ps (3.77489497744594108e-8f)));
    const __m256 z = _mm256_mul_ps (x, x);

    __m256 a = _mm256_add_ps (_mm256_mul_ps (_mm256_set1_ps (-1.9515295891e-4f), z),
                              _mm256_set1_ps (8.3321608736e-3f));
    a = _mm256_sub_ps (_mm256_mul_ps (a, z), _mm256_set1_ps (1.6666654611e-1f));
    a = _mm256_mul_ps (a, z);
    const __m256 ys = _mm256_add_ps (_mm256_mul_ps (a, x), x);

    __m256 b = _mm256_sub_ps (_mm256_mul_ps (_mm256_set1_ps (2.443315711809948e-5f), z),
                              _mm256_set1_ps (1.388731625493765e-3f));
    b = _mm256_add_ps (_mm256_mul_ps (b, z), _mm256_set1_ps (4.166664568298827e-2f));
    b = _mm256_mul_ps (b, z);
    b = _mm256_mul_ps (b, z);
    b = _mm256_sub_ps (b, _mm256_mul_ps (_mm256_set1_ps (0.5f), z));
    const __m256 yc = _mm256_add_ps (b, oneV);

    const __m256 sel = _mm256_or_ps (
        _mm256_castsi256_ps (_mm256_cmpeq_epi32 (j, _mm256_set1_epi32 (1))),
        _mm256_castsi256_ps (_mm256_cmpeq_epi32 (j, _mm256_set1_epi32 (2))));
    const __m256 s = _mm256_blendv_ps (_mm256_mul_ps (ys, sinSign), _mm256_mul_ps (yc, sinSign), sel);
    const __m256 c = _mm256_blendv_ps (_mm256_mul_ps (yc, cosSign), _mm256_mul_ps (ys, cosSign), sel);

    _mm256_storeu_ps (sout, s);
    _mm256_storeu_ps (cout, c);
}

inline void fastAtan2x8 (const float* yin, const float* xin, float* out) noexcept
{
    const __m256 yv = _mm256_loadu_ps (yin);
    const __m256 xv = _mm256_loadu_ps (xin);
    const __m256 signBit = _mm256_set1_ps (-0.0f);
    const __m256 ax = _mm256_andnot_ps (signBit, xv);
    const __m256 ay = _mm256_andnot_ps (signBit, yv);
    const __m256 mx = _mm256_max_ps (ax, ay);
    const __m256 mn = _mm256_min_ps (ax, ay);

    const __m256 tiny = _mm256_cmp_ps (mx, _mm256_set1_ps (1.0e-30f), _CMP_LE_OQ);
    const __m256 a = _mm256_div_ps (mn, mx);
    const __m256 s = _mm256_mul_ps (a, a);
    __m256 r = _mm256_add_ps (_mm256_mul_ps (_mm256_set1_ps (-0.0117212f), s),
                              _mm256_set1_ps (0.05265332f));
    r = _mm256_sub_ps (_mm256_mul_ps (r, s), _mm256_set1_ps (0.11643287f));
    r = _mm256_add_ps (_mm256_mul_ps (r, s), _mm256_set1_ps (0.19354346f));
    r = _mm256_sub_ps (_mm256_mul_ps (r, s), _mm256_set1_ps (0.33262347f));
    r = _mm256_add_ps (_mm256_mul_ps (r, s), _mm256_set1_ps (0.99997726f));
    r = _mm256_mul_ps (r, a);

    // if (ay > ax) r = 1.57079632679f - r;
    const __m256 ayGt = _mm256_cmp_ps (ay, ax, _CMP_GT_OQ);
    r = _mm256_blendv_ps (r, _mm256_sub_ps (_mm256_set1_ps (1.57079632679f), r), ayGt);
    // if (x < 0) r = pi - r;
    const __m256 xNeg = _mm256_cmp_ps (xv, _mm256_setzero_ps(), _CMP_LT_OQ);
    r = _mm256_blendv_ps (r, _mm256_sub_ps (_mm256_set1_ps (kPi), r), xNeg);
    // if (y < 0) r = -r;
    const __m256 yNeg = _mm256_cmp_ps (yv, _mm256_setzero_ps(), _CMP_LT_OQ);
    r = _mm256_xor_ps (r, _mm256_and_ps (yNeg, signBit));

    _mm256_storeu_ps (out, _mm256_blendv_ps (r, _mm256_setzero_ps(), tiny));
}
#endif

// Natural log, abs error ~1e-7 (x must be positive and finite).
inline float fastLog (float x) noexcept
{
    uint32_t bits;
    std::memcpy (&bits, &x, sizeof (bits));
    int e = static_cast<int> (bits >> 23) - 127;
    bits = (bits & 0x007FFFFFu) | 0x3F800000u;
    float m;
    std::memcpy (&m, &bits, sizeof (m));          // m in [1, 2)
    if (m > 1.41421356f) { m *= 0.5f; ++e; }      // m in [0.707, 1.414)
    const float t = (m - 1.0f) / (m + 1.0f);
    const float t2 = t * t;
    const float ln = 2.0f * t * (1.0f + t2 * (1.0f / 3.0f + t2 * (0.2f + t2 * (1.0f / 7.0f))));
    return ln + static_cast<float> (e) * 0.69314718f;
}

// Sine Limiter knee (the range is capped at -96 dB in). Linear up to
// `threshold`, then a hard-knee roll-off that is bounded by a FLOOR at 0.1 * threshold
// (20 dB below the knee). The value is continuous at the knee (out = threshold there) and
// strictly monotone down to the floor as x -> inf. Bounding the output by the floor is what
// makes the deepest setting able to drive a full-scale partial to <= 10^(threshold_dB - 20 dB):
// at the deepest setting (threshold = 10^(-96/20), i.e. -96 dBFS) that is
// <= 10^(-116/20) = -116 dBFS. The makeup gain in refinePeaks then restores the
// overall level, so the limiter is heard as a spectral distortion, not a volume drop.
// (The old soft knee asymptoted at 2*threshold and never reached it, capping the reduction
// short of any deep target.)
// threshold <= 0 or >= 1 (i.e. 0 dB = full scale) means "off" and returns x unchanged.
inline float softLimit (float x, float threshold) noexcept
{
    if (threshold <= 0.0f || threshold >= 1.0f || x <= threshold) return x;
    const float floor = 0.1f * threshold;   // hard floor, 20 dB below the knee
    return floor + (threshold - floor) / (1.0f + (x - threshold) / threshold);
}

// exp for small arguments (|y| <= ~0.7), rel error < 1e-5.
inline float fastExpSmall (float y) noexcept
{
    return 1.0f + y * (1.0f + y * (0.5f + y * (1.0f / 6.0f + y * (1.0f / 24.0f + y * (1.0f / 120.0f)))));
}

inline int roundUp8 (int n) noexcept { return (n + 7) & ~7; }

inline int nextPow2 (int64_t v)
{
    int64_t p = 1;
    while (p < v) p <<= 1;
    return static_cast<int> (p);
}

// ============================================================================
// Real FFT (radix-2 complex FFT of size N/2 + split post-process)
// forward: X[k] = sum x[n] exp(-j 2 pi k n / N), k = 0..N/2
// inverse: x[n] = (1/N) sum over the Hermitian-extended spectrum (so inverse(forward(x)) == x)
// ============================================================================
class RealFFT
{
public:
    void init (int order)
    {
        N = 1 << order;
        M = N / 2;

        rev.assign (static_cast<size_t> (M), 0);
        revIn2.assign (static_cast<size_t> (M), 0);
        const int bits = order - 1;
        for (int i = 0; i < M; ++i)
        {
            int r = 0;
            for (int b = 0; b < bits; ++b)
                if (i & (1 << b)) r |= 1 << (bits - 1 - b);
            rev[static_cast<size_t> (i)] = r;
            // destination-major bit reversal: zr[n] = in[2*rev[n]], so the
            // contiguous destination can be written by an 8-wide gather from `in`. rev is an
            // involution (rev[rev[n]] == n), hence this is exactly the old scatter loop.
            revIn2[static_cast<size_t> (i)] = 2 * r;
        }

        twr.clear();
        twi.clear();
        for (int size = 2; size <= M; size <<= 1)
        {
            const int half = size / 2;
            for (int j = 0; j < half; ++j)
            {
                const double ang = -2.0 * 3.14159265358979323846 * j / size;
                twr.push_back (static_cast<float> (std::cos (ang)));
                twi.push_back (static_cast<float> (std::sin (ang)));
            }
        }

        postC.resize (static_cast<size_t> (M + 1));
        postS.resize (static_cast<size_t> (M + 1));
        for (int k = 0; k <= M; ++k)
        {
            const double ang = 2.0 * 3.14159265358979323846 * k / N;
            postC[static_cast<size_t> (k)] = static_cast<float> (std::cos (ang));
            postS[static_cast<size_t> (k)] = static_cast<float> (std::sin (ang));
        }

        zr.assign (static_cast<size_t> (M), 0.0f);
        zi.assign (static_cast<size_t> (M), 0.0f);
    }

    int size() const noexcept { return N; }

    // in: N real samples. re/im: N/2 + 1 entries each.
    void forward (const float* in, float* re, float* im)
    {
        float* Zr = zr.data();
        float* Zi = zi.data();

#if defined(__AVX2__)
        int n = 0;
        for (; n + 7 < M; n += 8)
        {
            const __m256i idx = _mm256_loadu_si256 (reinterpret_cast<const __m256i*> (revIn2.data() + n));
            const __m256 vr = _mm256_i32gather_ps (in, idx, 4);
            const __m256 vi = _mm256_i32gather_ps (in + 1, idx, 4);
            _mm256_storeu_ps (Zr + n, vr);
            _mm256_storeu_ps (Zi + n, vi);
        }
        for (; n < M; ++n)
        {
            const int r = rev[static_cast<size_t> (n)];
            Zr[r] = in[2 * n];
            Zi[r] = in[2 * n + 1];
        }
#else
        for (int n = 0; n < M; ++n)
        {
            const int r = rev[static_cast<size_t> (n)];
            Zr[r] = in[2 * n];
            Zi[r] = in[2 * n + 1];
        }
#endif

        butterflies();

        // Split post-process. The k = 0 / k = M edges read the folded mirror (index 0);
        // every other k reads the mirror at M - k, so the bulk can run 8-wide with a
        // reversed load (per-bin arithmetic is unchanged, hence bit-identical).
        auto postBin = [&] (int k)
        {
            const int kk = (k == M) ? 0 : k;
            const int mk = (k == 0 || k == M) ? 0 : M - k;

            const float zrk = Zr[kk], zik = Zi[kk];
            const float zrm = Zr[mk], zim = Zi[mk];

            const float Er = 0.5f * (zrk + zrm);
            const float Ei = 0.5f * (zik - zim);
            const float Or = 0.5f * (zik + zim);
            const float Oi = -0.5f * (zrk - zrm);

            const float wr = postC[static_cast<size_t> (k)];
            const float wi = -postS[static_cast<size_t> (k)];

            re[k] = Er + (wr * Or - wi * Oi);
            im[k] = Ei + (wr * Oi + wi * Or);
        };

#if defined(__AVX2__)
        postBin (0);
        const __m256 halfV = _mm256_set1_ps (0.5f);
        const __m256 negHalfV = _mm256_set1_ps (-0.5f);
        const __m256 zeroV = _mm256_setzero_ps();
        const __m256i mirrorRev = _mm256_setr_epi32 (7, 6, 5, 4, 3, 2, 1, 0);
        int k = 1;
        for (; k + 7 < M; k += 8)
        {
            const __m256 zrk = _mm256_loadu_ps (Zr + k);
            const __m256 zik = _mm256_loadu_ps (Zi + k);
            const __m256 zrm = _mm256_permutevar8x32_ps (_mm256_loadu_ps (Zr + (M - k - 7)), mirrorRev);
            const __m256 zim = _mm256_permutevar8x32_ps (_mm256_loadu_ps (Zi + (M - k - 7)), mirrorRev);

            const __m256 Er = _mm256_mul_ps (halfV, _mm256_add_ps (zrk, zrm));
            const __m256 Ei = _mm256_mul_ps (halfV, _mm256_sub_ps (zik, zim));
            const __m256 Or = _mm256_mul_ps (halfV, _mm256_add_ps (zik, zim));
            const __m256 Oi = _mm256_mul_ps (negHalfV, _mm256_sub_ps (zrk, zrm));

            const __m256 wr = _mm256_loadu_ps (postC.data() + k);
            const __m256 wi = _mm256_sub_ps (zeroV, _mm256_loadu_ps (postS.data() + k));

            _mm256_storeu_ps (re + k,
                              _mm256_add_ps (Er, _mm256_sub_ps (_mm256_mul_ps (wr, Or), _mm256_mul_ps (wi, Oi))));
            _mm256_storeu_ps (im + k,
                              _mm256_add_ps (Ei, _mm256_add_ps (_mm256_mul_ps (wr, Oi), _mm256_mul_ps (wi, Or))));
        }
        for (; k < M; ++k) postBin (k);
        postBin (M);
#else
        for (int k = 0; k <= M; ++k) postBin (k);
#endif
    }

    // re/im: N/2 + 1 entries (Hermitian half spectrum). out: N real samples.
    void inverse (const float* re, const float* im, float* out)
    {
        float* Zr = zr.data();
        float* Zi = zi.data();
        const float invM = 1.0f / static_cast<float> (M);

        for (int k = 0; k < M; ++k)
        {
            const float xr = re[k], xi = im[k];
            const float yr = re[M - k], yi = -im[M - k];      // conj(X[M-k])

            const float Er = 0.5f * (xr + yr);
            const float Ei = 0.5f * (xi + yi);
            const float dr = 0.5f * (xr - yr);
            const float di = 0.5f * (xi - yi);

            const float wr = postC[static_cast<size_t> (k)];
            const float wi = postS[static_cast<size_t> (k)];   // conj(W^k) = cos + j sin
            const float Or = dr * wr - di * wi;
            const float Oi = dr * wi + di * wr;

            // Z = E + jO ; inverse DFT via forward DFT of conj(Z)
            const float zre = Er - Oi;
            const float zim = Ei + Or;
            const int r = rev[static_cast<size_t> (k)];
            Zr[r] = zre;
            Zi[r] = -zim;
        }

        butterflies();

        for (int n = 0; n < M; ++n)
        {
            out[2 * n]     = Zr[n] * invM;
            out[2 * n + 1] = -Zi[n] * invM;
        }
    }

private:
    void butterflies()
    {
        float* Zr = zr.data();
        float* Zi = zi.data();
        size_t off = 0;
        for (int size = 2; size <= M; size <<= 1)
        {
            const int half = size >> 1;
            const float* wr = twr.data() + off;
            const float* wi = twi.data() + off;

            int i = 0;
#if defined(__AVX2__)
            // 8 butterflies at a time across the (independent) j index. Each lane runs the
            // same two multiplies / add-sub as the scalar form, so the result is identical;
            // half is a power of two, hence no scalar tail once half >= 8.
            if (half >= 8)
            {
                for (; i < M; i += size)
                {
                    float* ar = Zr + i;
                    float* ai = Zi + i;
                    float* br = ar + half;
                    float* bi = ai + half;

                    for (int j = 0; j < half; j += 8)
                    {
                        const __m256 brv = _mm256_loadu_ps (br + j);
                        const __m256 biv = _mm256_loadu_ps (bi + j);
                        const __m256 wrv = _mm256_loadu_ps (wr + j);
                        const __m256 wiv = _mm256_loadu_ps (wi + j);
                        const __m256 tr = _mm256_sub_ps (_mm256_mul_ps (brv, wrv), _mm256_mul_ps (biv, wiv));
                        const __m256 ti = _mm256_add_ps (_mm256_mul_ps (brv, wiv), _mm256_mul_ps (biv, wrv));
                        const __m256 arv = _mm256_loadu_ps (ar + j);
                        const __m256 aiv = _mm256_loadu_ps (ai + j);
                        _mm256_storeu_ps (br + j, _mm256_sub_ps (arv, tr));
                        _mm256_storeu_ps (bi + j, _mm256_sub_ps (aiv, ti));
                        _mm256_storeu_ps (ar + j, _mm256_add_ps (arv, tr));
                        _mm256_storeu_ps (ai + j, _mm256_add_ps (aiv, ti));
                    }
                }
            }
            else if (size == 2)
            {
                // Last three stages: the scalar tail used to be the hot spot.
                // Eight butterflies at a time across the independent i index. The loads/shuffles
                // only move data; per lane the arithmetic is the exact scalar sequence (same
                // operands, no FMA), so the transform stays bit-identical.
                const __m256i deint = _mm256_setr_epi32 (0, 1, 4, 5, 2, 3, 6, 7);
                const __m256 wrv = _mm256_set1_ps (wr[0]);
                const __m256 wiv = _mm256_set1_ps (wi[0]);
                for (; i < M; i += 16)
                {
                    const __m256 v0r = _mm256_loadu_ps (Zr + i);
                    const __m256 v1r = _mm256_loadu_ps (Zr + i + 8);
                    const __m256 v0i = _mm256_loadu_ps (Zi + i);
                    const __m256 v1i = _mm256_loadu_ps (Zi + i + 8);

                    const __m256 ar = _mm256_permutevar8x32_ps (_mm256_shuffle_ps (v0r, v1r, 0x88), deint);
                    const __m256 br = _mm256_permutevar8x32_ps (_mm256_shuffle_ps (v0r, v1r, 0xDD), deint);
                    const __m256 ai = _mm256_permutevar8x32_ps (_mm256_shuffle_ps (v0i, v1i, 0x88), deint);
                    const __m256 bi = _mm256_permutevar8x32_ps (_mm256_shuffle_ps (v0i, v1i, 0xDD), deint);

                    const __m256 tr = _mm256_sub_ps (_mm256_mul_ps (br, wrv), _mm256_mul_ps (bi, wiv));
                    const __m256 ti = _mm256_add_ps (_mm256_mul_ps (br, wiv), _mm256_mul_ps (bi, wrv));
                    const __m256 oar = _mm256_add_ps (ar, tr), obr = _mm256_sub_ps (ar, tr);
                    const __m256 oai = _mm256_add_ps (ai, ti), obi = _mm256_sub_ps (ai, ti);

                    const __m256 lr = _mm256_unpacklo_ps (oar, obr), hr = _mm256_unpackhi_ps (oar, obr);
                    const __m256 li = _mm256_unpacklo_ps (oai, obi), hi = _mm256_unpackhi_ps (oai, obi);
                    _mm256_storeu_ps (Zr + i, _mm256_permute2f128_ps (lr, hr, 0x20));
                    _mm256_storeu_ps (Zr + i + 8, _mm256_permute2f128_ps (lr, hr, 0x31));
                    _mm256_storeu_ps (Zi + i, _mm256_permute2f128_ps (li, hi, 0x20));
                    _mm256_storeu_ps (Zi + i + 8, _mm256_permute2f128_ps (li, hi, 0x31));
                }
            }
            else if (size == 4)
            {
                // Four butterflies at a time: each block is [a0,a1,b0,b1]; the two shuffles
                // deinterleave a/b from two blocks each, then re-interleave the result.
                const __m256 wrv = _mm256_setr_ps (wr[0], wr[1], wr[0], wr[1], wr[0], wr[1], wr[0], wr[1]);
                const __m256 wiv = _mm256_setr_ps (wi[0], wi[1], wi[0], wi[1], wi[0], wi[1], wi[0], wi[1]);
                for (; i < M; i += 16)
                {
                    const __m256 v0r = _mm256_loadu_ps (Zr + i);
                    const __m256 v1r = _mm256_loadu_ps (Zr + i + 8);
                    const __m256 v0i = _mm256_loadu_ps (Zi + i);
                    const __m256 v1i = _mm256_loadu_ps (Zi + i + 8);

                    const __m256 ar = _mm256_shuffle_ps (v0r, v1r, 0x44);
                    const __m256 br = _mm256_shuffle_ps (v0r, v1r, 0xEE);
                    const __m256 ai = _mm256_shuffle_ps (v0i, v1i, 0x44);
                    const __m256 bi = _mm256_shuffle_ps (v0i, v1i, 0xEE);

                    const __m256 tr = _mm256_sub_ps (_mm256_mul_ps (br, wrv), _mm256_mul_ps (bi, wiv));
                    const __m256 ti = _mm256_add_ps (_mm256_mul_ps (br, wiv), _mm256_mul_ps (bi, wrv));
                    const __m256 oar = _mm256_add_ps (ar, tr), obr = _mm256_sub_ps (ar, tr);
                    const __m256 oai = _mm256_add_ps (ai, ti), obi = _mm256_sub_ps (ai, ti);

                    _mm256_storeu_ps (Zr + i, _mm256_shuffle_ps (oar, obr, 0x44));
                    _mm256_storeu_ps (Zr + i + 8, _mm256_shuffle_ps (oar, obr, 0xEE));
                    _mm256_storeu_ps (Zi + i, _mm256_shuffle_ps (oai, obi, 0x44));
                    _mm256_storeu_ps (Zi + i + 8, _mm256_shuffle_ps (oai, obi, 0xEE));
                }
            }
            else
            {
                // size == 8 (half == 4): one vector holds a and b of one butterfly, so two
                // butterflies run per iteration after a lane swap.
                const __m256 wrv = _mm256_setr_ps (wr[0], wr[1], wr[2], wr[3], wr[0], wr[1], wr[2], wr[3]);
                const __m256 wiv = _mm256_setr_ps (wi[0], wi[1], wi[2], wi[3], wi[0], wi[1], wi[2], wi[3]);
                for (; i < M; i += 16)
                {
                    const __m256 v0r = _mm256_loadu_ps (Zr + i);
                    const __m256 v1r = _mm256_loadu_ps (Zr + i + 8);
                    const __m256 v0i = _mm256_loadu_ps (Zi + i);
                    const __m256 v1i = _mm256_loadu_ps (Zi + i + 8);

                    const __m256 ar = _mm256_permute2f128_ps (v0r, v1r, 0x20);
                    const __m256 br = _mm256_permute2f128_ps (v0r, v1r, 0x31);
                    const __m256 ai = _mm256_permute2f128_ps (v0i, v1i, 0x20);
                    const __m256 bi = _mm256_permute2f128_ps (v0i, v1i, 0x31);

                    const __m256 tr = _mm256_sub_ps (_mm256_mul_ps (br, wrv), _mm256_mul_ps (bi, wiv));
                    const __m256 ti = _mm256_add_ps (_mm256_mul_ps (br, wiv), _mm256_mul_ps (bi, wrv));
                    const __m256 oar = _mm256_add_ps (ar, tr), obr = _mm256_sub_ps (ar, tr);
                    const __m256 oai = _mm256_add_ps (ai, ti), obi = _mm256_sub_ps (ai, ti);

                    _mm256_storeu_ps (Zr + i, _mm256_permute2f128_ps (oar, obr, 0x20));
                    _mm256_storeu_ps (Zr + i + 8, _mm256_permute2f128_ps (oar, obr, 0x31));
                    _mm256_storeu_ps (Zi + i, _mm256_permute2f128_ps (oai, obi, 0x20));
                    _mm256_storeu_ps (Zi + i + 8, _mm256_permute2f128_ps (oai, obi, 0x31));
                }
            }
#else
            {
                for (; i < M; i += size)
                {
                    float* ar = Zr + i;
                    float* ai = Zi + i;
                    float* br = ar + half;
                    float* bi = ai + half;

                    for (int j = 0; j < half; ++j)
                    {
                        const float tr = br[j] * wr[j] - bi[j] * wi[j];
                        const float ti = br[j] * wi[j] + bi[j] * wr[j];
                        br[j] = ar[j] - tr;
                        bi[j] = ai[j] - ti;
                        ar[j] += tr;
                        ai[j] += ti;
                    }
                }
            }
#endif
            off += static_cast<size_t> (half);
        }
    }

    int N = 0, M = 0;
    std::vector<int> rev, revIn2;
    std::vector<float> twr, twi, postC, postS, zr, zi;
};

} // namespace ss
