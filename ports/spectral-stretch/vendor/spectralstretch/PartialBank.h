#pragma once

// PartialBank.h
// ----------------------------------------------------------------------------
// The per-channel synthesis voices of the SpectralStretch engine:
//  - PartialBank: structure-of-arrays complex rotors (SIMD)
//  - NoiseLayer:  random-phase spectra shaped to a target level, overlap-added
// Plain C++17, no JUCE dependency.
// ----------------------------------------------------------------------------

#include "SpectralMath.h"

#if defined(__AVX2__)
 #include <immintrin.h>
#endif

namespace ss
{

// ============================================================================
// Sine partial bank: structure-of-arrays complex rotors.
// z <- z * r ; amp += step ; out += amp * Re(z)
// ============================================================================
struct PartialBank
{
    std::vector<float> zr, zi, rr, ri, amp, step;

    void init (int n)
    {
        zr.assign (static_cast<size_t> (n), 1.0f);
        zi.assign (static_cast<size_t> (n), 0.0f);
        rr.assign (static_cast<size_t> (n), 1.0f);
        ri.assign (static_cast<size_t> (n), 0.0f);
        amp.assign (static_cast<size_t> (n), 0.0f);
        step.assign (static_cast<size_t> (n), 0.0f);
    }

    void clear()
    {
        std::fill (zr.begin(), zr.end(), 1.0f);
        std::fill (zi.begin(), zi.end(), 0.0f);
        std::fill (rr.begin(), rr.end(), 1.0f);
        std::fill (ri.begin(), ri.end(), 0.0f);
        std::fill (amp.begin(), amp.end(), 0.0f);
        std::fill (step.begin(), step.end(), 0.0f);
    }

    // n must be a multiple of 8 and <= size.
    // phaseDecorrelation is applied per-hop in updateRotors() (Partials.cpp, step 8), not here:
    // jittering the unit rotor state once per hop is phase-only and energy-preserving. The
    // parameter is kept for API stability and is intentionally unused in the per-sample loop.
    float render (int n, [[maybe_unused]] float phaseDecorrelation = 0.0f) noexcept
    {
        float* Zr = zr.data();
        float* Zi = zi.data();
        const float* Rr = rr.data();
        const float* Ri = ri.data();
        float* A = amp.data();
        const float* S = step.data();

#if defined(__AVX2__)
 #if defined(__FMA__) || defined(_MSC_VER)
  #define SS_FMADD(a, b, c) _mm256_fmadd_ps (a, b, c)
  #define SS_FMSUB(a, b, c) _mm256_fmsub_ps (a, b, c)
 #else
  #define SS_FMADD(a, b, c) _mm256_add_ps (_mm256_mul_ps (a, b), c)
  #define SS_FMSUB(a, b, c) _mm256_sub_ps (_mm256_mul_ps (a, b), c)
 #endif
        __m256 acc0 = _mm256_setzero_ps();
        __m256 acc1 = _mm256_setzero_ps();
        int i = 0;
        for (; i + 16 <= n; i += 16)
        {
            {
                const __m256 zr0 = _mm256_loadu_ps (Zr + i), zi0 = _mm256_loadu_ps (Zi + i);
                const __m256 rr0 = _mm256_loadu_ps (Rr + i), ri0 = _mm256_loadu_ps (Ri + i);
                const __m256 nr = SS_FMSUB (zr0, rr0, _mm256_mul_ps (zi0, ri0));
                const __m256 ni = SS_FMADD (zr0, ri0, _mm256_mul_ps (zi0, rr0));
                _mm256_storeu_ps (Zr + i, nr);
                _mm256_storeu_ps (Zi + i, ni);
                const __m256 a = _mm256_add_ps (_mm256_loadu_ps (A + i), _mm256_loadu_ps (S + i));
                _mm256_storeu_ps (A + i, a);
                acc0 = SS_FMADD (a, nr, acc0);
            }
            {
                const int k = i + 8;
                const __m256 zr0 = _mm256_loadu_ps (Zr + k), zi0 = _mm256_loadu_ps (Zi + k);
                const __m256 rr0 = _mm256_loadu_ps (Rr + k), ri0 = _mm256_loadu_ps (Ri + k);
                const __m256 nr = SS_FMSUB (zr0, rr0, _mm256_mul_ps (zi0, ri0));
                const __m256 ni = SS_FMADD (zr0, ri0, _mm256_mul_ps (zi0, rr0));
                _mm256_storeu_ps (Zr + k, nr);
                _mm256_storeu_ps (Zi + k, ni);
                const __m256 a = _mm256_add_ps (_mm256_loadu_ps (A + k), _mm256_loadu_ps (S + k));
                _mm256_storeu_ps (A + k, a);
                acc1 = SS_FMADD (a, nr, acc1);
            }
        }
        for (; i < n; i += 8)
        {
            const __m256 zr0 = _mm256_loadu_ps (Zr + i), zi0 = _mm256_loadu_ps (Zi + i);
            const __m256 rr0 = _mm256_loadu_ps (Rr + i), ri0 = _mm256_loadu_ps (Ri + i);
            const __m256 nr = SS_FMSUB (zr0, rr0, _mm256_mul_ps (zi0, ri0));
            const __m256 ni = SS_FMADD (zr0, ri0, _mm256_mul_ps (zi0, rr0));
            _mm256_storeu_ps (Zr + i, nr);
            _mm256_storeu_ps (Zi + i, ni);
            const __m256 a = _mm256_add_ps (_mm256_loadu_ps (A + i), _mm256_loadu_ps (S + i));
            _mm256_storeu_ps (A + i, a);
            acc0 = SS_FMADD (a, nr, acc0);
        }

        __m256 acc = _mm256_add_ps (acc0, acc1);
        __m128 lo = _mm256_castps256_ps128 (acc);
        __m128 hi = _mm256_extractf128_ps (acc, 1);
        lo = _mm_add_ps (lo, hi);
        lo = _mm_add_ps (lo, _mm_movehl_ps (lo, lo));
        lo = _mm_add_ss (lo, _mm_shuffle_ps (lo, lo, 1));
        return _mm_cvtss_f32 (lo);
#else
        float acc[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
        for (int i = 0; i < n; i += 8)
        {
            for (int j = 0; j < 8; ++j)
            {
                const float a = Zr[i + j], b = Zi[i + j];
                const float c = Rr[i + j], d = Ri[i + j];
                const float nr = a * c - b * d;
                const float ni = a * d + b * c;
                Zr[i + j] = nr;
                Zi[i + j] = ni;
                const float am = A[i + j] + S[i + j];
                A[i + j] = am;
                acc[j] += am * nr;
            }
        }
        return ((acc[0] + acc[1]) + (acc[2] + acc[3])) + ((acc[4] + acc[5]) + (acc[6] + acc[7]));
#endif
    }
};

// ============================================================================
// Residual ring: the measured residual frames are overlap-added (>=4x,
// Hann) into this buffer; renderSample pops one sample at a time.
// ============================================================================
struct NoiseLayer
{
    std::vector<float> ring;
    int64_t mask = 0;
    bool live = false;
    int fadeHops = 0;

    void init (int ringSize)
    {
        ring.assign (static_cast<size_t> (ringSize), 0.0f);
        mask = ringSize - 1;
        live = false;
        fadeHops = 0;
    }

    void clear()
    {
        std::fill (ring.begin(), ring.end(), 0.0f);
        live = false;
        fadeHops = 0;
    }

    float pop (int64_t t) noexcept
    {
        float& r = ring[static_cast<size_t> (t & mask)];
        const float v = r;
        r = 0.0f;
        return v;
    }
};

} // namespace ss
