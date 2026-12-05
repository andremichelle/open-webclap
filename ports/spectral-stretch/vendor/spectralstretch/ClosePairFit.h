#pragma once
// ClosePairFit.h
// ----------------------------------------------------------------------------
// Internal helpers for the long-window close-pair resolver: the exact periodic-Hann
// response table and the two-line least-squares fit against the long spectrum. Kept out of
// ClosePair.cpp so both stay small; nothing here is part of the engine's public API.
// ----------------------------------------------------------------------------

#include <vector>

namespace ss
{
namespace closefit
{

struct Fit
{
    float hz[2] = { 0.0f, 0.0f };
    float amp[2] = { 0.0f, 0.0f };
    float ph[2] = { 0.0f, 0.0f };   // phase at the long frame's sample 0 (see linePhase)
    double q = 0.0;      // captured energy of the two-line model over the fit bins
    double q1 = 0.0;     // captured energy of the best one-line fit (same bins)
    double total = 0.0;  // total spectrum power over the fit bins
};

// Fills wr/wi with W(d) = sum_n w[n] e^{+i2 pi d n / N} for w[n] = 0.5(1 - cos(2 pi n / N)),
// d = (i - half) * stepBins. W is the analysis-sum convention (X_k = c W(f/bin - k)).
void buildHannTable (std::vector<float>& wr, std::vector<float>& wi, int windowN,
                     int half, float stepBins);

// Two-line least-squares fit of the long spectrum over [klo, khi] against
//   X[k] = c1 W(f1/binLow - k) + c2 W(f2/binLow - k),
// solving the 2x2 complex normal equations and maximizing the captured energy over
// (f1,f2) with a shrinking 5x5 grid. minSepHz bounds the two lines apart; fMainHz is the
// merged main-frame frequency used for the one-line reference q1.
bool twoLineFit (const std::vector<float>& wr, const std::vector<float>& wi, int half,
                 float stepBins, float binLow, const std::vector<float>& specRe,
                 const std::vector<float>& specIm, int klo, int khi, float minSepHz,
                 float seed0, float seed1, float fMainHz, Fit& out,
                 bool fixedFreq = false);

// Phase of one line at the long frame's centre (index n/2), same "phase at N/2" convention
// as refinePeaks(). The frame must already be windowed.
void linePhase (const std::vector<float>& windowedFrame, float hz, double fs, int n,
                float& cr, float& ci);

// W2(d) = sum_n w[n]^2 e^{+i2 pi d n / N}, for the step-5 frame-energy cross term of a
// split pair (w^2 = 3/8 - 1/2 cos + 1/8 cos 2). At d = 0 this is 3N/8.
void hannW2 (double d, double windowN, double& re, double& im);

} // namespace closefit
} // namespace ss
