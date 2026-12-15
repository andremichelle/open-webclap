#pragma once

// SpectralEngine.h
// ----------------------------------------------------------------------------
// Sinusoidal-model resynthesis engine for SpectralStretch: API + state.
// Plain C++17, no JUCE dependency (so it can be unit-tested on its own).
//
// Pipeline (per channel):
//   input -> circular history buffer
//   every hop: centred Hann FFT frame -> peak picking -> partial tracking
//              -> per-partial amplitude ramp + phase-locked rotor
//   per sample: bank of complex rotors (SIMD) [+ optional noise layer]
//   short (~5 ms) analysis at the same centre keeps the sines' energy locked to the
//   source's true short-time envelope (no pre-echo, crisp attacks)
//
// Implementation is split by concern so each file stays small (on purpose):
//   SpectralMath.h   shared fast math + real FFT
//   PartialBank.h    SIMD sine bank + noise layer
//   EngineCore.cpp   setup, reset, per-sample render, playhead, frame loading
//   Analysis.cpp     short-window/noise analysis setup, noise layer update
//   Partials.cpp     peak picking, partial tracking, rotor/amplitude updates
//   Shaping.cpp      v5 artistic stages: limiter, spectral gate, tilt, envelope lock
// ----------------------------------------------------------------------------

#include "SpectralMath.h"
#include "PartialBank.h"

#include <cstdint>
#include <memory>
#include <random>
#include <vector>

namespace ss
{

// Pitch-grid dial -> divisions per octave. 0 % is OFF (the block is skipped,
// bit-identical); above that the dial is exponential, from ~240 divisions (5-cent pixels)
// at the bottom to 1 division (octaves) at 100 %:
//     u = percent/100;  d = round(2^(log2(240) * (1 - u)))
// so 25/50/75/100 % give d = 61/15/4/1 (19.7/80/300/1200-cent steps). The dial is read once
// per hop; the grid is anchored at A4 = 440 Hz (see updateRotors step 8).
constexpr float kPitchQuantMaxDivisions = 240.0f;
inline int pitchQuantDivisions (float percent)
{
    if (! (percent > 0.0f))
        return 0;
    const float u = std::clamp (percent * 0.01f, 0.0f, 1.0f);
    const float k = std::log2 (kPitchQuantMaxDivisions);
    return static_cast<int> (std::lround (std::exp2 (k * (1.0f - u))));
}

// Release dial -> time constant in seconds. The dial is a single exponential from 0 (off) to
// kReleaseMaxSecs as the control rises (a = 2.5 below), so the short end keeps fine resolution:
//     t = kReleaseMaxSecs * (exp(a*u) - 1) / (exp(a) - 1),   u = clamp(value, 0, 1)
// 0.25/0.5/0.75/1 give ~77.6/222.7/493.6/1000 ms. The same helper feeds the engine's tracked
// decay and dying tail and the plugin's value text, so the two cannot drift apart.
constexpr float kReleaseMaxSecs = 1.0f;
constexpr float kReleaseCurveA    = 2.5f;
// Dying-tail cleanup. A dying partial is removed when its amplitude reaches ~-60 dB below the
// level it had while alive (1.07e-3 is -59.4 dB; the 0.6 dB offset aligns the hop-quantized
// tap's last frame with the wet's -60 dB crossing), with a 1e-4 absolute floor for very quiet
// partials and a hard cap of 7 time constants.
constexpr float kDyingCleanupGain  = 1.07e-3f;
constexpr float kDyingCleanupFloor = 1.0e-4f;
constexpr float kDyingMaxTaus      = 7.0f;
inline float releaseSeconds (float value)
{
    const float u = std::clamp (value, 0.0f, 1.0f);
    if (! (u > 0.0f))
        return 0.0f;
    return kReleaseMaxSecs * (std::exp (kReleaseCurveA * u) - 1.0f)
                           / (std::exp (kReleaseCurveA) - 1.0f);
}

// Hold dial -> musical period in seconds. The dial is a binary note value:
// index 0 = Off, 1..12 = 1/2048 .. 1/1. A whole note is four beats, so the period is
//     T = (240 / bpm) / 2^(12 - index)   seconds
// and one period is 2^(index - 10) beats (a 1/8 note at index 9 is half a beat). bpm <= 0
// falls back to the 120 BPM default.
constexpr int kHoldDivisions = 12;
inline double holdPeriodSecondsFor (int index, float bpm)
{
    if (index <= 0)
        return 0.0;
    const int i = std::min (index, kHoldDivisions);
    const double b = (bpm > 0.0f) ? static_cast<double> (bpm) : 120.0;
    return (240.0 / b) / std::pow (2.0, 12 - i);
}
inline double holdBeatsPerDivision (int index)
{
    const int i = std::clamp (index, 1, kHoldDivisions);
    return std::pow (2.0, i - 10);
}
// The same period in output hops: round(T * fs / hop), at least one hop. The finest
// divisions at a fast tempo are shorter than the analysis hop; clamped to one hop they
// behave like the per-hop path.
inline int holdPeriodHopsFor (int index, float bpm, double fs, int hop)
{
    if (index <= 0)
        return 0;
    const double seconds = holdPeriodSecondsFor (index, bpm);
    const long long hops = std::llround (seconds * fs / static_cast<double> (std::max (1, hop)));
    return static_cast<int> (std::max (1LL, hops));
}

// All per-sample parameters in one struct. speed/pitch/refractor are v4 controls;
// every artistic control is an exact identity at its default:
//   formantSemis (0), release (0), cutoff (0 = spectral gate off),
//   spectralTilt (0 = flat), phaseDecorrelation (0),
//   sineLimiterThreshold linear amplitude (>= 1 or <= 0 = off),
//   interpolation (cubic = v4 behaviour).
// Interpolation of the analysis frames: off = stepped (no interpolation, granular sound),
// linear, cubic (default, v4 behaviour).
// ============================================================================
// Read-only analysis snapshot for the UI.
// A plain copy of existing per-channel state for the editor's spectrograph —
// the live partials being synthesized and the smoothed noise-floor shape.
// NO audio behaviour change: `takeSpectrumView()` (below) is a
// `const noexcept` pure read of the members the audio path already writes
// (EngineCore.cpp), so the audio path and the ctest oracle are structurally
// unaffected. This is the guardrail's one exception (spec §8).
// The identity fields are display metadata only: `birthGen` is a
// per-slot counter the tracker increments when a free slot is re-born, so the
// spectrograph can tell a continuing partial from a reused slot. It is never
// read by the audio/render path (golden renders stay byte-identical).
// ============================================================================
struct PartialInfo
{
    float freq = 0.0f;        // Hz, MEASURED input frequency (what the analysis tracker saw)
    float amp = 0.0f;         // linear amplitude (already shaped by comp/envGain)
    // The frequency the rotor actually renders this hop: the measured f times the
    // pitch / refractor / clone-spread ratio (fEff in updateRotors). A pure read of existing
    // rotor state — the spectrograph can now follow the Pitch control. `freq` is kept as the
    // measured value for compatibility; the audio path never reads this field.
    float renderFreq = 0.0f;  // Hz
    // Read-only partial identity: the bank slot plus the birth generation of that
    // slot. The UI connects only lines with the same (slot, birth), so a slot reused by a new
    // partial starts a new trace instead of drawing a vertical bar across the discontinuity.
    int slot = -1;
    uint32_t birth = 0;
    // Display metadata: 0 = measured input partial, 1 = clone ghost,
    // 2 = blur-diffusion ghost. Never read by the audio path; it lets the
    // spectrograph (and the oracle) tell the synthesised cloud from the measured lines.
    int ghost = 0;
    // Display metadata: true while the slot is in its dying tail (the measured peak is gone,
    // the rotor is held and the amplitude is exponentially fading). Never read by audio.
    bool dying = false;
};

struct ChannelView
{
    std::vector<PartialInfo> partials;   // live partials, in render order
    std::vector<float> noiseBandHz;      // fine-band centre Hz
    std::vector<float> noiseBandRms;     // smoothed noise-floor shape (linear)
    float residual = 0.0f;               // engine residual, 0..1
};

// Read-only hop-rate partial tap for the spectrograph. The engine already
// computes the live partials every analysis hop (N/32, ~750 Hz at 48 kHz Auto); the UI
// used to read only 20 snapshots per second and stamp each into several pixel columns,
// which is the source of the 10x staircase. These frames publish the SAME state at
// ~250 Hz wall time, so the display can interpolate the true motion at every content-time
// column. No DSP path reads or writes this outside the tap at the end of a hop.
struct PartialFrameLine
{
    uint64_t key = 0;   // (channel, slot, birth)
    float hz = 0.0f;    // renderFreq (fEff, incl. pitch/refractor/clone)
    float amp = 0.0f;   // linear bank amplitude
    // Display metadata: true while the slot is in its dying tail. A dying line's pitch is
    // constant (the engine freezes it at death), so the trail must step rather than ramp it.
    bool dying = false;
    // Display metadata: 0 measured, 1 clone ghost, 2 blur ghost.
    int ghost = 0;
};

struct PartialLineView
{
    double time = 0.0;  // content time of the analysis centre, seconds
    uint64_t key = 0;
    float hz = 0.0f;
    float amp = 0.0f;
    bool dying = false;
    int ghost = 0;
};

// One identity-key packing shared by the engine tap and the UI (the same
// layout is used in UiSpectroTrace.h). A slot reuse starts a new birth generation, so a
// re-born partial never bridges to the old trace.
inline uint64_t partialKey (int channel, int slot, uint32_t birth) noexcept
{
    return (static_cast<uint64_t> (static_cast<uint32_t> (channel)) << 48)
         | (static_cast<uint64_t> (static_cast<uint32_t> (slot)) << 32)
         | static_cast<uint64_t> (birth);
}


struct SpectrumView
{
    double sampleRate = 0.0;
    int fftSize = 0;
    int hop = 0;
    int latency = 0;
    int numChannels = 0;
    std::vector<ChannelView> channels;

    // ---- playhead / buffer fields ----------------------
    // Filled by extendWithPlayhead() (below); zero/empty until then.
    int64_t writeCount = 0;     // head of the input history
    double  readPos      = 0.0; // analysis playhead (sample index into history)
    double  effSpeed     = 1.0; // actual playhead advance last hop
    double  lagMax       = 0.0; // lookback horizon (maxZoneSeconds * fs)
    std::vector<float> historyL;   // chan[0].buf, last H samples
    std::vector<float> historyR;   // chan[1].buf, last H samples (empty if mono)
    int historyLength = 0;         // H (the number of samples copied)
};

enum class Interp { off, linear, cubic };
// Per-partial pitch motion *within* an analysis hop. The analysis-frame resampling
// (Interp, above) is a separate, offline/test-only concern: the plugin always renders cubic
// frames and exposes this enum as the visible "Interpolation" control instead.
//   hold   - constant per hop at the midpoint of the two bracketing measurements (the default,
//            and the original behaviour)
//   linear - the rendered frequency ramps linearly across the hop from the previous measurement
//   cubic  - a C1 cubic Hermite path through the last three measurements (continuous value/slope)
enum class PitchGlide { hold, linear, cubic };
struct Params
{
    float speed = 1.0f;
    float pitchSemis = 0.0f;
    float formantSemis = 0.0f;   // amplitude-envelope warp in st; 0 = exact no-op (no frequency change)
    float refractor = 0.0f;
    float release = 0.0f;
    // The 0..1 control maps to seconds with ONE exponential curve (releaseSeconds above):
    // 0 = off, 1 = kReleaseMaxSecs (1 s). It is the time constant of BOTH the tracked
    // amplitude decay and the dying tail a partial enters when its measured peak disappears.
    // release = 0 skips the branch entirely (the v4 one-hop ramp, bit-identical).
    // Pluck / per-harmonic decay: the release time becomes a function of the
    // partial's RANK h (0 = lowest tracked peak, ascending frequency). It SHAPES an existing
    // release and is used by both the tracked decay and the dying tail, so release == 0 keeps
    // the exact v4 linear ramp and Pluck has no effect there (documented composition rule):
    //     tau(h) = releaseSeconds(release) · fs · pluckShape(h)
    // Fade   (curve 0): pluckShape = 1 / (1 + amount·h)            -> highs decay faster
    // Linger (curve 1): pluckShape = 1 + 3·amount·min(h, span)/span -> highs ring longer
    //                    (span = kPluckBloomRankSpan, capped at 1 + 3 = 4 at amount 1)
    // pluckAmount == 0 is the exact no-op path (shape is not evaluated; tau unchanged).
    float pluckAmount = 0.0f;      // 0..1 (plugin % · 0.01); 0 = off
    int   pluckCurve = 0;          // 0 = Fade (bright -> dull), 1 = Linger (highs ring)
    // Spectral gate (SpectralSuite-style). cutoff 0 = OFF and an exact no-op (the
    // gain law is not evaluated at all; the raw formula would give gate_high = 0 and still
    // multiply everything by balance^3). For cutoff > 0 the gate is a per-partial gain:
    //     gate_high = cutoff^10, gate_low = cutoff * 0.6
    //     amplitude >= gate_high -> * balance^3      (strong side)
    //     amplitude <  gate_low  -> * (1-balance)^4  (weak side)
    //     otherwise              -> * 0              (middle zone; only reachable near cutoff 1)
    // At balance 1.0 (the default) the strong side passes at unity and the weak side is
    // multiplied by (1-1)^4 = 0, so cutoff > 0 is a hard spectral cutoff; lower balance
    // values fade the strong side down and the weak side up (the crossfade).
    // It is applied as a SMEARED gain (one-pole over kGateSmearSeconds), never as a peak
    // removal, so gated content fades over ~the analysis window instead of dying in one hop.
    float cutoff = 0.0f;       // 0..1 linear amplitude, 0 = off; displayed in dB
    float balance = 1.0f;      // 0..1 weak/strong crossfade; 1 = hard cut (inert while cutoff == 0)
    float spectralTilt = 0.0f;
    float phaseDecorrelation = 0.0f;
    float sineLimiterThreshold = 1.0f;
    // Harmonic cloning: duplicate the live partial set at a fixed shift, at a
    // per-clone amplitude, with a small stable per-clone detune. cloneAmount 0 = exact
    // no-op (no ghost is spawned at all). cloneSpread 0 = clones land exactly on the shift.
    float cloneAmount = 0.0f;      // 0..1 (plugin % · 0.01); 0 = off
    float cloneShift = 12.0f;      // semitones, -24..24; ghost freq = f · 2^(shift/12)
    float cloneSpread = 0.15f;     // 0..1 (plugin % · 0.01); stable per-clone detune depth
    // Spectral comb (report §2.4): a smooth AMPLITUDE comb. Each
    // partial's amplitude target (in updateRotors) is multiplied by
    //     gain_j = 1 - combSweep * 0.5 * (1 - cos(2*pi*combNotches*log2(fEff_j/kCombRefHz) + combPhase))
    //     combPhase += 2*pi * combRate * hop / fs        (radians, once per hop)
    // so partials near the notch frequencies are attenuated and the rest pass. It is a pure
    // gain: no rotor rotation, so it cannot shift a partial's frequency or create ring-mod /
    // hop-rate phase sidebands, and the notches are visible in the rendered amplitude and in
    // takeSpectrumView. Sweep = depth (0..1), Notches = cycles per octave, Rate = pattern
    // motion (combPhase). combSweep == 0 skips the block entirely (exact no-op).
    float combSweep = 0.0f;        // 0..1 (plugin % · 0.01); 0 = off
    int   combNotches = 2;         // 1..16; comb cycles per octave (frequency spacing)
    float combRate = 0.0f;         // 0..10 Hz sweep rate; 0 = static (inert while sweep == 0)
    // Harmonic blur is a GHOST-DIFFUSION spawner (step 6a in Blur.cpp), not a
    // cross-blur of the existing peak amplitudes. For every
    // measured partial it spawns a deterministic cloud of K = blurWidth ghosts at
    //     f_j * 2^(+/-m * step)   (pairs, m = 1..K/2, step = kBlurStepOct*(1 - blurTension))
    // with the linear energy ramp e_m = (N-m+1)/(N+1) shared by the two ghosts of a pair.
    // The cloud + its source carry exactly the source's power, so this is a redistribution,
    // not a gain. blurAmount is the energy crossfade: 0 = exact no-op (no ghost is spawned and
    // the path is bit-identical), 100 % = the full cloud. blurTension converges the cloud
    // symmetrically: 0 = the +/-1/6-octave steps, +1 = all ghosts on the source (absorbed, so
    // the setting passes the source unchanged), -1 = widest.
    float blurAmount = 0.0f;       // 0..1 (plugin % · 0.01); 0 = off
    int   blurWidth = 2;           // 2..8 even; number of ghost partials per source
    float blurTension = 0.0f;      // -1..+1; 0 = symmetric, +1 = collapsed, -1 = widest
    Interp interpolation = Interp::cubic;
    PitchGlide pitchGlide = PitchGlide::hold;   // per-hop partial pitch motion
    // pitchQuant is a 0..100 % EXPONENTIAL dial that
    // pixelates the measured source onto a grid anchored at A4 = 440 Hz:
    //     f = 440 * 2^(round(log2(f/440) * d) / d),  d = pitchQuantDivisions(pitchQuant)
    // d falls exponentially from ~240 divisions (5-cent pixels) to 1 (octaves) as the dial
    // rises; 0 % skips the step entirely (exact no-op = the golden render is bit-identical).
    // The snap is a measurement-side step (applyPitchGrid, before the blur/clone spawners and
    // tracking), so Pitch / Refractor / clone shift / the blur cloud all move off the snapped
    // source rather than being re-gridded after the transform.
    // timeQuant is a GLOBAL frame hold expressed as a musical time division: 0 = off (the
    // per-hop path, bit-identical), 1..12 = 1/2048 .. 1/1 relative to the host tempo. Every
    // period one "tick" runs the whole analysis/synthesis update (peaks, close pairs, bank
    // cap/fold, gate/tilt/blur, tracking incl. births/deaths, amplitudes, phases, grid snap,
    // frame targets). Between ticks the model is frozen; the only thing that moves is the
    // rendered PITCH, which follows the Interpolation mode between the last two frame targets
    // over the frame interval: Hold = one flat value per frame, Glide = a linear ramp,
    // Smooth = a smoothstep ramp. The clock runs in OUTPUT time, so it is independent of the
    // hop divisor.
    // The first hop after enable/reset/seek is a tick.
    float pitchQuant = 0.0f;    // 0..100 % dial; 0 = off (exponential grid, see above)
    int   timeQuant = 0;        // 0 = Off, 1..12 = 1/2048 .. 1/1 (see holdPeriodHopsFor)
    // Host tempo for the hold division. Default 120 so a direct engine render is
    // deterministic; <= 0 also falls back to 120.
    float bpm = 120.0f;
    // Host transport follow. When true the Hold clock is referenced to the host musical
    // grid instead of the last reset: a tick happens at the first output hop at or after each
    // division boundary (transportPpq / transportSample describe the current output sample).
    // The UI tap is then stamped with the host sample time, so the spectrograph is
    // latency-corrected to the same host time as the audible wet. False (free-run) keeps the
    // reset-anchored clock and the content-time tap exactly as before.
    bool   transportFollow = false;
    double transportSample = 0.0;    // host sample time of the current output sample
    double transportPpq = 0.0;       // host PPQ (beats) of the current output sample
    bool   transportPpqValid = false;
};

// ============================================================================
// The engine
// ============================================================================
class SpectralEngine
{
public:
    // ---- tuning constants -------------------------------------------------
    // Bank cap (the model size). 512 is the default; 1024/2048 carry the extra
    // partials a large FFT resolves on dense material. Every per-slot array is sized by this
    // cap; the bank only renders the live prefix (loopCount), so a larger cap costs nothing
    // when the material does not fill it.
    static constexpr int    kMaxPartials   = 2048;
    static constexpr int    kDefaultBankSize = 512;
    // Glide/smooth split every analysis hop into this many constant-increment
    // sub-blocks. Every supported hop is N/32 with N a power of two >= 512, so hop is always
    // a multiple of 8; the boundary check in renderSample is exact.
    static constexpr int    kPitchGlideSegments = 8;
    static constexpr int    kMaxChannels   = 2;
    static constexpr double kWindowSeconds = 0.0426;  // long analysis window (frequency resolution)
    static constexpr int    kHopDivisor    = 32;      // default hop = window / 32
    // The analysis hop is a divisor choice: Fine N/64, Normal N/32 (the default above,
    // so existing renders are bit-identical), Coarse N/16. It drives the analysis cadence, CPU,
    // the reported latency (M + hop), the tap stride and the low-band update cadence.
    static constexpr double kShortSeconds  = 0.0053;  // short analysis window (time resolution)
    static constexpr float  kEnvDeadDb     = 0.25f;   // short/long energy mismatch ignored below this (hysteresis)
    static constexpr float  kEnvMaxBoostDb = 15.0f;   // max boost applied on a detected attack
    static constexpr float  kEnvMinDb      = -40.0f;  // max attenuation (pre-/post-echo removal)
    static constexpr float  kEnvRiseDb     = 2.0f;    // rise above recent average that counts as an attack
    // A per-hop model overshoot deeper than this is treated as a genuine echo /
    // artifact (the source has essentially nothing in the band) and followed immediately;
    // shallower overshoot must persist for kEnvPersistHops hops first.
    static constexpr float  kEnvDeepDb     = 10.0f;
    // Consecutive hops a shallow per-band model overshoot must last before the
    // envelope lock attenuates it. A per-hop source null (unresolved close partials) is a
    // one-hop event; pre-/post-echo and a mis-resolved distribution last several hops.
    static constexpr int    kEnvPersistHops = 2;
    // Jacobi iterations of the step-4 joint leakage correction. One step
    // removes a close neighbour's first-order lobe bias; the second step re-estimates against
    // the residuals of the first, worth ~2 dB on the close-tone chord. The second iteration
    // re-estimates only the resolvable few-sinusoid clusters (kLeakageMaxCluster); a densely
    // filled spectrum keeps the first step, where the second adds cost but no accuracy
    // (measured: white noise / prog-amen unchanged within 0.01 dB).
    static constexpr int    kLeakageIters = 2;
    static constexpr int    kLeakageMaxCluster = 4;   // largest active-peak cluster that takes the 2nd step
    // A frame with more active partials than this is a dense field, not a
    // resolved few-line superposition; the second step is a noise-fitting step there (measured:
    // no score change on noise / hard-edged square while paying the cost), so it is skipped.
    static constexpr int    kLeakageMaxActive = 64;
    // Bank-cap spectral distribution. When a hop resolves MORE local maxima than
    // the bank can hold (the large FFTs on dense material: at 48 kHz / N = 16384 the amen
    // break finds ~1800 peaks for 512 slots), keeping the globally strongest peaks empties
    // the top octaves (the score's selTilt only partly compensates the 1/f programme level),
    // which reads as a spectral cutoff. The peak list is therefore split into OCTAVE bands
    // from the scan's low cut up, every non-empty band keeps an equal share of the bank and
    // the remainder goes to the band with the largest relative deficit (so no decade is
    // dropped and the dense top bands still get the most slots). The peaks that do
    // not fit are not spilled anywhere: their measured POWER is folded into the band's kept
    // peaks (applyBankFold), so the energy stays in the sines the bank actually emits. A hop
    // that fits the bank is untouched (exact no-op).
    static constexpr int    kQuotaBands  = 16;   // >= ceil(log2(Nyquist / 5 Hz)) = 14 at 192 kHz
    // Linger curve: the per-rank release multiplier reaches its maximum at this
    // rank (all higher partials get `1 + kPluckBloomGain·amount`), capped at 4 at amount 1.
    static constexpr float  kPluckBloomRankSpan = 8.0f;
    static constexpr float  kPluckBloomGain = 3.0f;
    // Dedicated sub-cut low-band tracker (LowBand.cpp). Only active when the main
    // peak scan's low cut (kLo * binHz) is above ~8 Hz, i.e. at the small FFT sizes / Auto
    // where a 10 Hz tone lives in the DC bin and cannot be a tracked partial. It analyses a
    // longer, past-window (~0.17 s) so the low band is resolved, and carries a single strong,
    // stable line into the ordinary bank at every speed. Each channel measures its own
    // presence/level/phase; the follower adopts the master's frequency only when both carry the
    // same line. The window is past-only (the main frame's future is limited to M samples), so
    // its measured phase is extrapolated to the main frame centre; a steady low tone is
    // reproduced, a transient one is not (documented in architecture.md).
    static constexpr float  kLowBandWindowSeconds = 0.17f;
    static constexpr int    kLowBandUpdateHops   = 16;   // one long FFT per 16 hops
    static constexpr int    kLowBandStableUpdates = 3;   // consecutive stable detections before a birth
    static constexpr float  kLowBandMinAmp       = 0.01f;   // ~-40 dBFS: below this, no line
    static constexpr float  kLowBandPurity       = 0.45f;   // peak power share of the low band
    // L/R coherence of the sub-cut line: each channel measures its own
    // presence/level/phase, and (when the rotors free-run, speed != 1) the follower adopts the
    // master's measured FREQUENCY only when both channels carry a line at the same frequency
    // (within this tolerance). A line only one channel has stays there, never invented in the
    // other. At unit speed each channel renders its own measurement and the step-8 lock holds
    // the image.
    static constexpr float  kLowBandSharedHz     = 1.0f;
    // A tonal line is far above the searched band's median bin power; low-band
    // noise is not (measured: 10/15/20 Hz tones ~>900x, white noise ~2-10x). This is the
    // gate that keeps the dedicated path from inventing a tone in broadband noise.
    static constexpr float  kLowBandPeakToMedian = 30.0f;
    // Long-window close-pair resolver (ClosePair.cpp). The main frame at Auto
    // (2048 @ 48 kHz, 23.4 Hz/bin, Hann main lobe ~94 Hz) merges a pair 10-40 Hz apart into
    // one local maximum whose measured amplitude/frequency beat at the difference. The same
    // long FFT (0.17 s, 5.86 Hz bins) resolves them; this path splits the merged main
    // peak into two measured partials. It reuses that FFT (no new per-hop cost); the pair is
    // measured once per kLowBandUpdateHops hops and held between updates, so the split does
    // not toggle. It only touches the low-mid band, requires exactly one main-frame local
    // maximum around the pair, and only splits when a two-line least-squares fit (with the
    // exact Hann response) finds two real lines above the absolute/fit gates: noise and a
    // single tone's lobe never become a pair. Steady pairs only (the window is past-only).
    static constexpr float  kClosePairMaxHz          = 500.0f;  // low-mid band top
    static constexpr float  kClosePairSpanBins       = 4.0f;    // search half-width, main-frame bins
    static constexpr float  kClosePairMaxSepBins     = 2.0f;    // wider pairs are main-frame resolved
    static constexpr float  kClosePairMatchPadBins   = 0.75f;   // main-frame peaks covered by a split
    static constexpr int    kClosePairMax            = 4;       // simultaneous pairs per channel
    static constexpr float  kClosePairMinSepLowBins  = 0.8f;    // two "distinct" lines, long-frame bins
    static constexpr float  kClosePairMinAmp         = 0.01f;   // ~-40 dBFS per line
    static constexpr float  kClosePairFitGain        = 1.005f;  // Q2 >= 1.005 * Q1 (second line is real)
    static constexpr float  kClosePairEnergyFrac     = 0.80f;   // two-line model explains >= 80 % of the window
    static constexpr float  kClosePairPurity         = 0.50f;   // pair lobe power share of the window
    static constexpr int    kClosePairHoldUpdates    = 2;       // updates a matched pair may miss
    static constexpr float  kClosePairConfirmHz      = 1.0f;    // same line, consecutive updates (birth)
    static constexpr float  kClosePairConfirmAmp     = 2.5f;    // level ratio allowed while confirming
    static constexpr float  kClosePairWStepBins      = 0.04f;   // exact-Hann W table resolution
    static constexpr float  kClosePairWRangeBins     = 64.0f;   // table half-width (long-frame bins)
    // Spectral-gate smear time constant. The per-partial gate gain follows its
    // hard strong/weak decision with a one-pole of this time constant, so the decision is
    // averaged over ~2 analysis windows (kWindowSeconds) instead of stepping in one hop.
    // 0.08 s keeps the one-pole's own per-hop gain change below ~1 dB even at N = 32768
    // (hop 21.3 ms), and
    // the 20 dB part of a strong->weak fade takes ~0.2 s (a tail, not a click).
    static constexpr float  kGateSmearSeconds = 0.08f;
    // Stereo image lock: time constant of the per-partial one-pole that averages the
    // measured L/R relative phase before it is imposed on the (unlocked) rotors at speed != 1.
    // A one-pole must average the per-hop phase-estimate noise of the two channels'
    // independent peak measurements without lagging a moving image. The optimum depends on
    // the band: the low bass is stable, so it averages over ~30 ms; the mid follows the drum
    // image at ~15 ms; the high band is short-lived and must follow at ~5 ms. The values are
    // in CONTENT time (the coefficient divides by the playback speed), so a 200 % render
    // averages less wall time and a 50 % render more, which keeps the image statistics tied
    // to the material rather than to the play rate.
    static constexpr float  kImageSmearLow = 0.03f;
    static constexpr float  kImageSmearMid = 0.015f;
    static constexpr float  kImageSmearHigh = 0.005f;
    // A held tick's measured phase/image correction is applied through the rotor increment
    // over at most this many held hops (fewer when the hold period is shorter). Two hops is
    // enough to keep the waveform continuous while still landing the correction promptly.
    static constexpr int    kHoldImageSpreadHops = 2;
    // Shared-pair amplitude gate for the step-8b image lock. The lock imposes the measured
    // L/R relative phase, which is meaningful only when both channels really carry the same
    // partial. A hard-panned line leaves a weak leakage/estimate in the other channel, and
    // its phasor is noise: imposing it steps the panned channel's rotor every time the pair
    // or the estimate changes (audible as a one-sided click at non-unit speed). A pair is
    // image-locked only when both measured amplitudes are above the floor and within this
    // ratio (0.5 = 6 dB); otherwise the destination keeps its own measured phase.
    static constexpr float  kImageMinAmp      = 1.0e-3f;
    static constexpr float  kImageAmpRatio    = 0.5f;
    // Pitch-modulation click fix: time constant of the per-channel one-pole that
    // smooths the effective pitch-lock factor lockP. The hard lock window (|pitch| < 0.02 st)
    // is crossed in less than one hop by a normal pitch LFO, so the one-hop lock correction
    // (delta = lockW * e / hop) steps in/out and is audible as a click at every zero crossing.
    // 15 ms spreads it over ~11 hops. At the defaults (pitch 0, speed 1, refractor 0) the
    // targets are a constant 1 and the one-poles are exactly 1, so the default render is
    // bit-identical; a constant pitch/speed setting is seeded on the first locked hop, so it
    // is reproduced exactly too (the refractor term is not smoothed).
    static constexpr float  kLockSmearSeconds = 0.015f;
    // When the unit-speed lock is ramping (a moving speed crossing |1|, or the playhead
    // clamping to 1.0x), the accumulated phase error can be large. Cap the lock's phase
    // correction rate so it is corrected as a short glide instead of a one-hop phase jump:
    // the rotor's temporary frequency offset stays below this. The cap only applies while
    // ch.lockSSmooth < 1, so the default speed-1 render (where it is exactly 1) is untouched.
    static constexpr float  kLockMaxRateHz = 50.0f;
    // Phase decorrelation: per-hop jitter half-width (radians) at depth 1. Coherent structures
    // (a click spike, a tone's in-band energy) lose level ~(1 - (sin j / j)^2), so j is capped
    // where that stays inside the ~1 dB energy budget: j = 0.8 rad -> -0.95 dB at full depth.
    static constexpr float  kPhaseJitterRad = 0.8f;
    // Clone spread: max detune (semitones) at cloneSpread 1. Drawn from the seeded
    // per-slot detune[] stream, mirrored per channel (ch.cloneSign) so L != R when spread > 0.
    static constexpr float  kCloneMaxDetuneSt = 0.5f;
    // Blur ghost cloud. kBlurMaxGhosts is the control's maximum (K = blurWidth).
    // kBlurStepOct is the per-step ratio in octaves (one whole tone, so the K=8 cloud spans
    // +/- 4 steps at tension 0 and twice that at -1).
    // The weight is the linear energy ramp (N-m+1)/(N+1) over the pairs; blurTension scales
    // both sides' step symmetrically (1 - T), so +1 collapses the cloud onto the source.
    static constexpr int    kBlurMaxGhosts = 8;
    static constexpr float  kBlurStepOct   = 1.0f / 6.0f;
    // Sine-limiter global makeup-gain cap. At the deepest setting (-96 dB,
    // threshold 10^(-96/20) = 1.585e-5) a full-scale partial is limited to ~0.1*t = 1.585e-6,
    // so the amplitude ratio can reach ~6.3e5 (~116 dB). 1e7 (140 dB) leaves margin for a
    // partial far above the threshold and bounds a near-silent total ePost (division safety).
    // This is ONE scalar for all partials, so the makeup cannot re-tilt a band.
    static constexpr float  kMakeupMax = 1.0e7f;
    // Fixed comb reference frequency (Hz). The amplitude law has a peak at
    // f = kCombRefHz * 2^(k/notches) and a notch halfway between (at 2^((k+0.5)/notches)).
    // 311 Hz = 440/sqrt(2): with Notches 1 the 440 Hz partial lands on a notch, with
    // Notches 2/4 it lands on a peak — the oracle uses exactly this to pin that the notch
    // positions move with Notches.
    static constexpr float  kCombRefHz = 311.0f;

    // ------------------------------------------------------------------ setup
    // hopDivisor is 64 (Fine), 32 (Normal, the default) or 16 (Coarse). The default
    // keeps the original hop exactly: hop = max(16, N / kHopDivisor), latency = M + hop.
    void prepare (double sampleRate, int numChannels, int fftSize, double maxZoneSeconds = 30.0,
                  int hopDivisor = kHopDivisor);

    // Re-select the FFT size mid-playback WITHOUT wiping the input history or losing the
    // playhead (a plain prepare() would zero writeCount and recreate the channel buffers).
    // Preserves the most recent input samples and the write count; clears the (now stale)
    // synthesis state via resetSynth(). This is the single-threaded convenience form.
    void reprepare (int fftSize);

    // The same FFT-size change, split so the AUDIO THREAD never waits for
    // the expensive part (the sub-bin calibration table, FFT tables, buffers):
    //   buildFftChange(fftSize)  call WITHOUT the audio lock (message thread): builds the
    //                            complete new N-dependent state into a scratch engine while
    //                            audio keeps rendering the old one. Cheap to abandon.
    //   commitFftChange()        call UNDER the audio lock: copies the recent input history
    //                            into the new ring buffers and swaps the state (the only
    //                            pause the audio thread ever sees - measured ~1 ms for a
    //                            30 s history).
    // buildFftChange() is idempotent (a newer call discards the uncommitted one); prepare()
    // discards any pending change. The 4-argument form takes the runtime settings the plugin
    // otherwise writes from the audio thread (bank size / residual / seed), so building
    // off-lock never reads a field the audio thread is writing; the 1-argument form uses the
    // engine's own current settings (single-threaded callers only).
    // buildFftChange also carries the hop divisor: a hop change is applied through
    // the same off-lock build / under-lock commit path as an FFT-size change (and, like it, is
    // a host PDC jump because latency = M + hop changes).
    void buildFftChange (int fftSize);
    void buildFftChange (int fftSize, int hopDivisor);
    void buildFftChange (int fftSize, int newBankSize, float newResidual, int newSeed);
    void buildFftChange (int fftSize, int newBankSize, float newResidual, int newSeed, int hopDivisor);
    void commitFftChange();
    bool hasPendingFftChange() const noexcept { return pending != nullptr; }

    // v4's rate-based FFT sizing (the "Auto" default): keeps the long analysis window
    // (~kWindowSeconds) constant in time, so N scales with the sample rate.
    //   44.1/48 kHz -> 2048,  88.2/96 kHz -> 4096,  176.4/192 kHz -> 8192.
    static int autoFFTSize (double sampleRate);

    // Clears all synthesis state (not the input history) and re-syncs the playhead.
    // Call it right AFTER writeFrame() of the current sample.
    void resetSynth();

    // Audible locate within the input history (FREE RUN only at the UI level).
    // Clears the synth state and sets the analysis playhead to `sample`, clamped to the
    // retained history / latency window. The UI tap epoch is bumped so the spectrograph
    // drops traces from the old position. Message thread, under the plugin's engine lock.
    void seekToSample (int64_t sample) noexcept;

    // Re-sync the synthesis state and playhead to the latest input (the same reset a host
    // start/locate performs) but mark the tap epoch as a seek. The spectrograph then keeps
    // its pre-locate trace and re-anchors its column grid at the new position instead of
    // stalling across the content it skipped. The audio reset is identical to resetSynth().
    void seekToLatest() noexcept;

    int getLatencySamples() const noexcept { return latency; }
    int getFFTSize() const noexcept { return N; }
    int getHopSize() const noexcept { return hop; }
    int getHopDivisor() const noexcept { return hopDivisor; }   // 64 / 32 / 16
    // Pure reads of the analysis playhead for the UI: the processor tags
    // each wet sample with the engine's ACTUAL analysis position instead of mirroring it (the
    // mirror drifts and is not reset by resetSynth(), e.g. after a mid-playback FFT change).
    // No DSP path reads these; they are const noexcept accessors like the three above.
    double getReadPos() const noexcept { return readPos; }
    int64_t getWriteCount() const noexcept { return writeCount; }
    // Test-only read of the global frame-hold clock: the number of hold ticks since the
    // last reset. A plain counter incremented where a tick runs, so it has no audio effect;
    // the offline gate uses it to measure the tick period of each hold division.
    int getHoldTickCountForTest() const noexcept { return holdTickCount; }
    // Number of measured births that reclaimed a dying slot because the bank was full. A
    // read-only diagnostic (the dense-material gate prints it); it has no audio effect.
    uint64_t getDyingReclaimCount() const noexcept { return dyingReclaims; }
    // Step-8b image-lock pair counts: pairs accepted by the shared-pair amplitude gate and
    // pairs skipped by it. Test-only, no audio effect.
    void getImageLockPairCountsForTest (uint64_t& applied, uint64_t& skipped) const noexcept
    {
        applied = imageLockApplied;
        skipped = imageLockSkipped;
    }
    // Matched pairs whose q one-pole was updated while the amplitude gate skipped their
    // phase write (test-only). A warm count > 0 proves the state stays current through a skip.
    uint64_t getImageLockQWarmSkippedForTest() const noexcept { return imageLockQWarmSkipped; }
    // Per-band (0 = <150 Hz, 1 = 150 Hz..1 kHz, 2 = >1 kHz) coverage of the image lock:
    // rendered peaks in each channel, matched pairs, and the amplitude gate's verdict.
    // Test-only; the counts never affect the audio.
    void getImageLockBandCountsForTest (uint64_t peaks[2][3], uint64_t matched[3],
                                        uint64_t applied[3], uint64_t skipped[3]) const noexcept
    {
        for (int c = 0; c < 2; ++c)
            for (int b = 0; b < 3; ++b) peaks[c][b] = imageLockPeaks[c][b];
        for (int b = 0; b < 3; ++b)
        {
            matched[b] = imageLockMatched[b];
            applied[b] = imageLockBandApplied[b];
            skipped[b] = imageLockBandSkipped[b];
        }
    }
    // The largest image phase correction of one hop, with the state that produced it
    // (test-only; enabled with setImageLockTraceForTest). The correction is applied as a
    // ramp over the coming hop, so it is not a rotor state step: `stepRad` is the applied
    // phase correction, `rawStepRad` the measured residual, `qErrRad` the measured relative
    // phase minus the rotor's current relative phase, `hopsSinceWrite` the hops since this R
    // slot last got a correction, `refChanged` whether the matched L reference identity
    // differed from the last one used.
    struct ImageLockTraceEvent
    {
        double stepRad = 0.0, rawStepRad = 0.0, qErrRad = 0.0, time = 0.0;
        float freq = 0.0f, amp = 0.0f;
        int hopsSinceWrite = -1, refChanged = 0;
    };
    void getImageLockWorstEventForTest (ImageLockTraceEvent& out) const noexcept { out = imageLockWorst; }
    // Every image phase write applied while the trace is on, in hop order. The offline
    // churn diagnostic attributes click-detector events to these writes; the audio path only
    // appends while setImageLockTraceForTest(true) is active.
    void getImageLockWriteEventsForTest (std::vector<ImageLockTraceEvent>& out) const
    {
        out = imageLockWrites;
    }
    void setImageLockTraceForTest (bool on) noexcept { diagImageLockTrace = on; }
    // Distribution of the matched pairs' weaker/stronger measured amplitude, 10 equal
    // buckets over (0,1]. Test-only.
    void getImageLockRatioHistogramForTest (uint64_t* out10) const noexcept
    {
        for (int k = 0; k < 10; ++k) out10[k] = imageLockRatioHist[k];
    }

    // Read-only UI snapshot: copies the live partials
    // (freq/amp, plus 's rendered frequency renderFreq, per channel)
    // + the smoothed noise-floor shape. Pure reads of
    // existing members — no state writes, no non-const calls, no engine-state
    // allocation (only the returned copy allocates). See EngineCore.cpp.
    SpectrumView takeSpectrumView() const noexcept;

    // Read-only UI snapshot extension: fills the
    // playhead/buffer fields of a SpectrumView — writeCount, readPos,
    // effSpeed, lagMax, plus the last `historyLength` samples of the input
    // history per channel, via the existing const copyRange (it already
    // handles ring wrap-around and zero-fills out-of-range). Pure reads of
    // existing members — no state writes, no non-const calls, no new state
    // (only the caller's view copy allocates). See EngineCore.cpp.
    void extendWithPlayhead (SpectrumView& v, int historyLength) const noexcept;

    // Read-only UI copy of the input history AROUND an absolute input
    // position: `length` mono-mixed samples starting at `start` (0.5*(L+R), the
    // same mix the waveform displays). Uses the existing const copyRange, so
    // ring wrap-around, positions below 0 and positions past the newest input
    // are already handled (zero-filled). This is what lets the 10 ms Follow
    // window show A even when the analysis playhead is far behind the newest
    // input (the UI's high-resolution ring only holds the newest ~4096
    // samples). Pure read of existing members: no state writes, no non-const
    // calls, no audio-path involvement (run_tests never calls it).
    void copyHistoryAt (int64_t start, int length, std::vector<float>& monoOut) const noexcept;

    // Read-only hop-rate partial tap (see PartialFrameLine above).
    // The caller (PluginProcessor) must hold the engine lock while draining; the audio
    // thread publishes frames under the same lock, so the ring needs no seqlock. `cursor`
    // is owned by the reader and is advanced to the current write index. A cursor that
    // fell behind the retained ring is clamped to the oldest frame still present.
    uint64_t getPartialEpoch() const noexcept { return partialEpoch; }
    // Current tap write index and whether the epoch change came from a seek
    // (start from the current index) rather than prepare/FFT (start from 0).
    uint64_t getPartialFrameWrite() const noexcept { return partialFrameWrite; }
    // The tap write index at the most recent seek. Draining from here (instead of the current
    // write head) delivers the frames published in the same block as a host locate.
    uint64_t getPartialFrameSeekCursor() const noexcept { return partialSeekFrame; }
    bool getPartialEpochIsSeek() const noexcept { return partialEpochIsSeek; }
    void drainPartialFrames (uint64_t& cursor, std::vector<PartialLineView>& out) const;

    void setSeed (int newSeed, bool force = false);
    void setBankSize (int n) noexcept { bankSize = std::clamp (n, 2, kMaxPartials); }
    // A/B switch for the close-pair resolver: the stereo-image
    // gate renders the same material with the split disabled to measure the envelope delta.
    // The plugin never calls it; resolution is enabled by default and this is not an audio
    // parameter (a plain field, never read by any control).
    void setClosePairResolutionForTest (bool on) noexcept { closePairTestOff = ! on; }
    void setResidual (float r01) noexcept { residual = std::clamp (r01, 0.0f, 1.0f); }

    // Offline click-localisation switches. Plain fields, never plugin parameters; every one
    // defaults off/0, so the normal render is bit-identical. `noLowBand` skips the dedicated
    // low-band line and the close-pair resolver on the non-unit-speed path only;
    // `nearCutExtraBins` widens the near-cut stabilisation band by that many main bins
    // (1 -> ~23-70 Hz, 3 -> ~23-94 Hz at the default FFT size). The hop tap publishes the
    // partial list every analysis hop instead of at the ~250 Hz UI cadence, for the
    // per-hop jump metrics.
    void setDiagClickSwitchesForTest (bool noImageLock, bool noStereoCouple, bool noStereoFix,
                                      bool noLowBand, bool forceLock, int nearCutExtraBins) noexcept
    {
        diagNoImageLock = noImageLock;
        diagNoStereoCouple = noStereoCouple;
        diagNoStereoFix = noStereoFix;
        diagNoLowBand = noLowBand;
        diagForceLock = forceLock;
        diagNearCutExtraBins = nearCutExtraBins;
    }
    void setHopTapForTest (bool on);
    // Read-only analysis counters for the offline bank-size table: the live partials the
    // bank renders (what takeSpectrumView reports) and the candidate local maxima the last
    // hop's scan measured before the bank cap was applied. Pure reads, no allocation.
    int getLivePartialCountForTest (int channel) const noexcept;
    int getCandidatePeakCountForTest (int channel) const noexcept;
    // Bytes held by the hop-rate display ring (frames x lines per frame). The ring stores a
    // bounded per-channel selection, not the whole bank, so this stays ~5 MB at bank 2048.
    size_t getPartialFrameMemoryBytesForTest() const noexcept;

    // ------------------------------------------------------------------ audio
    // Call once per sample, BEFORE renderSample / delayedDry.
    void writeFrame (const float* in) noexcept
    {
        const size_t idx = static_cast<size_t> (writeCount & mask);
        for (int c = 0; c < nCh; ++c)
            chan[static_cast<size_t> (c)]->buf[idx] = in[c];
        ++writeCount;
    }

    // Input delayed by exactly getLatencySamples() (aligned with the wet signal).
    float delayedDry (int c) const noexcept
    {
        const int64_t i = writeCount - 1 - latency;
        if (i < 0) return 0.0f;
        return chan[static_cast<size_t> (c)]->buf[static_cast<size_t> (i & mask)];
    }

    void renderSample (const Params& p, float* wetOut);

private:
    // One measured close pair held between long-window updates. `hz`/`amp` are the
    // two lines from the two-line fit; `cr`/`ci` are their unit phasors at the long frame's
    // centre (`center`), extrapolated to the current main centre every hop. Applying the pair
    // every hop (not only on the measurement update) is what keeps the split from toggling.
    struct ClosePair
    {
        float hz[2] = { 0.0f, 0.0f };
        float amp[2] = { 0.0f, 0.0f };
        float cr[2] = { 1.0f, 1.0f };
        float ci[2] = { 0.0f, 0.0f };
        double center = 0.0;
        int miss = 0;
    };
    struct Channel
    {
        std::vector<float> buf;
        PartialBank bank;
        std::vector<float> trkFreq;     // last measured Hz of each slot
        std::vector<float> renderFreq; // last RENDERED Hz of each slot (fEff)
        std::vector<float> prevEffC;    // last effective cycles/sample of each slot
        // Cubic pitch glide history: the measurement two hops ago, clamped at
        // births/resets exactly like prevEffC (a born slot seeds both to its own fEffC).
        std::vector<float> prevEffC2;
        // Per-slot constant rotor increments for the kPitchGlideSegments sub-blocks
        // of the current hop (linear/cubic only; step/hold never write/read these). The
        // angles are the sub-block mean frequencies, and glideRr/glideRi are the unit rotor
        // increments including the hop's phase-lock correction.
        std::vector<float> glideAng, glideRr, glideRi;
        std::vector<int>   glideSlots;   // slots updated this hop (linear/cubic)
        int                glideCount = 0;
        // Global frame hold: the rendered frequency target at the current tick
        // (frameFreq) and at the previous tick (frameFreqPrev). Between ticks these two are
        // the endpoints of the Interpolation; renderFreq is the interpolated
        // value the rotor actually plays. Cleared by resetSynth.
        std::vector<float> frameFreq, frameFreqPrev;
        // Pending phase correction (radians) per slot for the frame-hold path. A tick's
        // measured phase/image correction is applied through the rotor increment over the
        // held hops that follow (imgCorrHopsLeft slices), not as a rotor-state write, so the
        // rendered waveform stays continuous while the model steps.
        std::vector<float> imgCorr;
        int imgCorrHopsLeft = 0;
        std::vector<uint8_t> alive, matched;
        // Dying slots: a tracked partial that lost its measured peak while release > 0. It
        // stays alive/rendered/tapped, keeps its rotor phase and its last reliable rendered
        // frequency (the increment is re-set to that frequency at death), and its amplitude
        // decays exponentially. dyingTauHops is the per-hop time constant (already shaped by
        // Pluck), dyingAmp0 the reference level the -60 dB cleanup floor is measured from,
        // dyingElapsed the hops spent dying. slotRank is the partial's rank in the last
        // measured peak list, so the dying tail uses the same Pluck shape as the tracked decay.
        // Without release every array is zero, so the default path is unchanged.
        std::vector<uint8_t> dying;
        std::vector<float> dyingTauHops, dyingAmp0, dyingElapsed;
        // Live-slot release state written at a tick and consumed by the per-hop release
        // stage (release > 0 only). relTarget is the tick's amplitude target, relTauHops the
        // Pluck-shaped time constant in hops; relActive marks a slot whose current amplitude
        // is decaying toward it. The stage advances amp one output hop toward the frozen
        // target every hop, so the release time does not stretch with the frame-hold period.
        std::vector<uint8_t> relActive;
        std::vector<float> relTarget, relTauHops;
        std::vector<int> slotRank;
        // Slow-follow peak of each slot's rendered amplitude (release > 0 only). It is the
        // reference for the dying cleanup: the tail ends ~60 dB below the level the partial
        // had while it was alive, not below the (already release-lagged) level at death.
        std::vector<float> slotRefAmp;
        // Last reliable rendered frequency (release > 0 only): updated only while the measured
        // peak is still strong. The last few hops of a fading peak can bias the frequency
        // estimate (the window truncation pulls it down), and a dying partial must not be
        // frozen on that biased value.
        std::vector<float> slotRefFreq;
        // Per-slot birth generation for the read-only UI identity (never read by audio).
        std::vector<uint32_t> birthGen;
        // Per-slot ghost kind of the last rotor update (0 measured, 1 clone,
        // 2 blur). Display metadata only: takeSpectrumView reports it, the audio path never
        // reads it.
        std::vector<uint8_t> slotGhost;
        // stable blur-ghost identity of the slot (plan index, -1 otherwise) for the
        // master/follower image pairing.
        std::vector<int> slotGhostKey;
        // Per-slot blur ghost stereo image q (R = L * q) for the ghost image lock.
        std::vector<float> ghostQr, ghostQi;
        std::vector<uint8_t> ghostQOk;
        std::vector<int> order, newOrder;
        int orderCount = 0;
        int loopCount = 8;
        NoiseLayer noise;
        uint32_t phaseRng = 1u;   // per-channel stream for phase decorrelation (seeded per channel, so L != R)
        float cloneSign = 1.0f;   // +1 (L) / -1 (R): mirrors the clone-spread detune per channel (L != R)
        float comp = 1.0f;
        bool compInit = false;
        std::vector<float> bandRms;     // smoothed noise-floor shape (fine bands)
        std::vector<float> envSlow;     // slow average of the short-window band energy
        // Consecutive hops the band's model overshoot has persisted (step 6).
        std::vector<int> envBelow;
        // Spectral-gate gain per slot, one-pole-smoothed over hops (1 = open).
        std::vector<float> gateGain;
        // Step-8 staging: a channel's step-1..7 peak list while the other channel is
        // analysed (the pk* arrays are shared scratch).
        int npPeaks = 0;
        // Candidate local maxima the last hop's scan measured before the bank cap
        // (diagnostic read only; >= npPeaks when the cap bound).
        int lastCandidatePeaks = 0;
        std::vector<float> stFreq, stAmp, stCr, stCi, stGate, stGrid;
        std::vector<float> stEnvGain;
        std::vector<int>   stBand, stSlot;
        std::vector<uint8_t> stBorn, stGhost;
        std::vector<int> stGhostKey;
        // dedicated sub-cut low-band tracker state (LowBand.cpp)
        bool   lowValid = false;
        int    lowTick = 0;
        int    lowStable = 0;
        int    lowMiss = 0;
        float  lowHz = 0.0f;
        float  lowAmp = 0.0f;
        float  lowCr = 1.0f, lowCi = 0.0f;
        double lowCenter = 0.0;
        float  lowCandHz = 0.0f;
        float  lowCandAmp = 0.0f;
        // Near-cut line frequency (speed != 1 only). The long window measures the low bass
        // band just above the cut; its stable frequency replaces the short frame's noisy
        // per-hop estimate on the main-scan peak that is already there. Nothing is injected.
        bool   nearValid = false;
        int    nearStable = 0;
        int    nearMiss = 0;
        float  nearHz = 0.0f;
        float  nearCandHz = 0.0f, nearCandAmp = 0.0f;
        std::vector<uint8_t> stLow;
        // Close-pair state measured from the same long FFT (ClosePair.cpp). The
        // pairs are re-measured every lowUpdateHops hops and applied every hop. `cand` holds
        // the previous update's unconfirmed detection: a pair must be seen on two consecutive
        // updates before it is split (a single FM/vibrato line is never accepted).
        ClosePair pairs[kClosePairMax];
        int nPairs = 0;
        ClosePair cand[kClosePairMax];
        int nCand = 0;
        // relative-phase (stereo image) lock state of the DST channel (R): per-slot
        // smoothed measured relative phasor (L->R) and a valid flag (reset on a birth).
        std::vector<float> imgCr, imgCi;
        std::vector<uint8_t> imgOk;
        // Identity of the reference partner last used for the image phase write:
        // slot index and that slot's birth generation. A slot can be reused by a new partial
        // (same index, new birth), which is a new absolute phase reference exactly like a slot
        // change; comparing both avoids imposing the new birth's absolute phase in one hop.
        std::vector<int> imgSinceWrite, imgRefSlot;
        std::vector<uint32_t> imgRefBirth;
        // Per-channel one-pole-smoothed pitch-lock factor lockP and unit-speed factor lockS
        // (see updateRotors). The first hop that applies a lock seeds each from that hop's
        // target, so a constant pitch/speed setting reproduces the original render exactly.
        float lockPSmooth = 1.0f;
        bool  lockPInit = false;
        float lockSSmooth = 1.0f;
        bool  lockSInit = false;
    };

    // EngineCore.cpp
    void allocate (int fftSize);   // (re)creates all N-dependent state; leaves history/playhead alone
    void advancePlayhead (double speed) noexcept;
    // Between ticks: set every live rotor's increment and renderFreq from the
    // Interpolation between the last two frame targets. Dying slots are skipped
    // (they keep the increment and frequency frozen at death). `progress` is the elapsed
    // fraction of the current frame interval (0 at a tick, ->1 just before the next one).
    // freezeAmp also zeroes bank.step so the amplitudes hold between ticks.
    void applyHeldPitch (Channel& ch, const Params& p, float progress, bool freezeAmp);
    // Per-hop release envelope, run on the output clock after the frame-hold stage and
    // before the bank renders. Dying slots fade and clean up every hop; live slots move
    // toward the tick's frozen relTarget at the same per-hop exponential. release == 0
    // returns immediately (the one-hop path is bit-identical).
    void applyReleaseStage (Channel& ch, const Params& p);
    void publishPartialFrame (double center) noexcept;   // hop-rate UI tap
    void allocatePartialFrameStorage();   // (re)creates the hop-rate ring for the tap mode
    void copyRange (const Channel& ch, int64_t start, int count, float* dst) const noexcept;
    void loadFrameN (const Channel& ch, double center, int n, const float* win, float* dst, Interp interp);

    // Partials.cpp
    // The per-hop pipeline runs in two orders. At speed ~1 (or when a feature
    // deliberately diverges the channels, see stereoFixApplies()) it is the original
    // per-channel order: analyseFrame -> updateRotors (step 8) -> updateNoise (step 9), with
    // no staging and no coupling, bit-identical to the original code. When the stereo fix
    // applies, BOTH channels' analyses (steps 1-7 + step 9, which reads that channel's live
    // measured peak list) run first; each channel's peak list is staged in the Channel. Then
    // coupleStereoFrequencies() (step 7b) puts matched L/R partials on one common frequency,
    // each channel's updateRotors runs from its staged list, and lockStereoImage() (step 8b)
    // restores the measured L/R relative phase.
    void analyseFrame (Channel& ch, double center, const Params& p, bool stage);
    // The stereo fix is a non-unit-speed path (the step-8 phase lock already holds the image
    // at unit speed). It applies only while the content at the playhead is correlated and no
    // control deliberately diverges the channels. The verdict uses lrCorrelation() and is
    // latched with hysteresis, so a DAW pause (silence at the write head) cannot toggle it.
    bool stereoFixApplies (const Params& p) noexcept;
    // broadband normalised L/R correlation of the 4096 input samples ending at the playhead
    // (readPos, clamped to the retained history): ~1 for a shared-content (tiny-image) pair,
    // ~0 for genuinely different channel content or when the playhead has no content yet.
    float lrCorrelation() const noexcept;
    void stagePeaks (Channel& ch, int np);
    void restorePeaks (Channel& ch);
    // One-to-one stereo peak pairing by MUTUAL nearest frequency. Both peak lists are
    // ascending, so a two-pointer pass finds each peak's nearest partner in the other list;
    // a pair is kept only when the choice is mutual. Fills pairA[i] / pairB[j] with the
    // partner index or -1 and returns the pair count. A greedy merge with a fixed tolerance
    // can pair a peak with a neighbour that itself prefers another peak, which in dense
    // high-frequency content puts two different partials on one frequency (and on one image
    // phase); mutual nearest cannot.
    int matchStereoPeaks (const Channel& a, const Channel& b, float tolScale = 1.0f,
                          bool greedy = false);
    void coupleStereoFrequencies (Channel& a, Channel& b, const Params& p);   // caller: stereoFixApplies
    // step 8b: impose the measured (time-smoothed) L/R relative phase of matched
    // partials on the free-running rotors, so the stereo image survives a non-unit speed.
    void lockStereoImage (Channel& ref, Channel& dst, const Params& p);   // caller: stereoFixApplies
    int pairA[kMaxPartials] = {};   // matchStereoPeaks scratch (ref -> dst index / -1)
    int pairB[kMaxPartials] = {};   // matchStereoPeaks scratch (dst -> ref index / -1)
    int  pickPeaks();
    // step 3: keep `bankSize` of `np` detected peaks with the per-octave
    // distribution described at kQuotaBands; the dropped peaks' power is summed
    // per band into foldDrop.
    int  selectBankPeaks (int np);
    // step 4b: fold each band's dropped power into its kept peaks (uniform band
    // gain sqrt(1 + P_drop/P_keep)). Called from refinePeaks right after the step-4
    // measurement, so the folded amplitudes are ordinary measured peaks for every later step.
    void applyBankFold (int np);
    // step 6b: append one ghost peak per (budgeted) live peak, at cloneShift.
    int  appendClonePeaks (int np, const Params& p);
    // step 6a: spawn the blur-diffusion ghost cloud around every measured peak.
    // Runs BEFORE the clones (both consume the bank; measured partials always win, the cloud
    // is bounded by the remaining slots). Channel 0 publishes the plan and the other channel
    // adopts the same ghost frequencies/phases, so L/R stay coherent (no image widening).
    int  appendBlurGhosts (int np, const Params& p, bool master);
    // Ghost-only stereo image lock at unit speed: R's blur ghosts adopt L's rotor
    // rotated by the measured input image at their own frequency.
    void lockBlurGhostImage (Channel& ref, Channel& dst);
    void trackPartials (Channel& ch, int np, const Params& p);
    void updateRotors (Channel& ch, int np, const Params& p);
    // step 6p: snap every measured peak onto the exponential pitch grid anchored at A4 and
    // store the signed offset. Runs before the ghosts/tracking so the transforms act on the
    // snapped source; pitchQuant == 0 leaves the peak list untouched (exact no-op).
    void applyPitchGrid (int np, const Params& p);

    // LowBand.cpp 
    void prepareLowBand();   // (re)builds the optional sub-cut long-window analyser
    // Measures (once every kLowBandUpdateHops hops) and injects (every hop) the single
    // tracked sub-cut line. Returns the peak count, with the low peak inserted at index 0
    // (ascending frequency). np is unchanged when the path is off / no line is tracked.
    // `stabiliseNearCut` lets the same long-window measurement supply the stable frequency of
    // a main-scan line in the first bin above the cut (the main scan keeps presence, amplitude
    // and phase); it never injects one. The measurement runs at every speed.
    int appendLowPeak (Channel& ch, int np, float& ePart, double center, const Params& p,
                       bool allowClosePairs = true, bool stabiliseNearCut = false);

    // ClosePair.cpp 
    void prepareClosePairs();   // (re)builds the exact-Hann W table for the long window
    // Runs on a long-window update tick (low spectrum already in lowRe/lowIm/lowMag2):
    // re-fits every held pair and detects new ones from the main peak list.
    void measureClosePairs (Channel& ch, int np, double centerLow);
    // Runs EVERY hop: splits each held pair out of the main peak list (replace the merged
    // peak, or insert both lines when the main frame shows the pair in a beat null).
    int applyClosePairs (Channel& ch, int np, float& ePart, double center);

    // Shaping.cpp
    void refinePeaks (const float* P, const float* R, const float* I, int np, const Params& p, float& ePart);
    // Step-4 pass 1 for ONE measured peak (sub-bin frequency + calibrated amplitude
    // + phase at the window centre). Shared by refinePeaks (kept peaks) and the bank-cap
    // distribution (selectBankPeaks measures the dropped peaks' power with it).
    void refineMeasuredPeak (const float* P, const float* R, const float* I, int k, float mag,
                             float& freq, float& ampRaw, float& cr, float& ci) const noexcept;
    void leakageCorrect (int np);   // step 4 pass 1b: joint (leakage-corrected) re-estimation
    void buildCalibration();   // step 4: inverts the biased 3-bin sub-bin fit; called from allocate
    void applySpectralGate (Channel& ch, const float* P, int np, float ePart, const Params& p);
    void envelopeLock (Channel& ch, double center, int np, const Params& p);

    // Analysis.cpp
    float hannKernelLut (float d) const noexcept;
    void buildLongKernel();   // exact periodic-Hann transform W(d)/(N/2) for the long window
    void shortBandPower (const Channel& ch, double center, float* out, Interp interp = Interp::cubic);
    void estimateNoiseShape (Channel& ch, int np);
    // Subtract one sinusoid's complex Hann-lobe spectrum from a spectrum of length n
    // (measured freq/amp/phase, phase advanced by advSamples from the analysis centre).
    void subtractSinusoid (int n, float freq, float amp, float cr, float ci, float advSamples,
                           float* specRe, float* specIm) const noexcept;
    void updateNoise (Channel& ch, int np, double center, double nCenter, const Params& p);
    // Build the measured residual spectrum (input short frame minus the emitted
    // partials) into nsRe/nsIm and blend it to the residual energy share. Split out of
    // updateNoise as the layer's single builder (the only texture layer).
    void buildMeasuredResidual (Channel& ch, int np, double center, double nCenter, const Params& p);
    // Value of the measured model envelope (envFreq/envAmp, `ne` entries) at f:
    // piecewise-linear in log frequency, flat-extrapolated outside the measured range.
    float modelEnvelopeAt (float f, int ne) const noexcept;
    int  buildModelEnvelope (int np) noexcept;   // fills envFreq/envAmp from pkAmpMeas

    // One-time setup (Analysis.cpp)
    void prepareShortAnalysis();
    void prepareNoise();

    // ------------------------------------------------------------------ data
    double fs = 48000.0;
    int nCh = 2;
    int N = 2048, M = 1024, hop = 64, latency = 1088;
    int hopDivisor = kHopDivisor;   // active analysis hop divisor (64 / 32 / 16)
    float binHz = 23.4375f;
    int kLo = 1, kHi = 1000;
    // The step-5 frame-energy reference keeps its original 20 Hz low bound even
    // when the peak scan's low cut is lowered. This is the no-op guard for the golden rows:
    // a signal with no sub-cut content gets the same compensation reference as before.
    int kFrameLo = 1;
    float gateM2 = 0.0f;

    int bufSize = 0;
    int64_t mask = 0;
    int64_t writeCount = 0;
    int64_t outCount = 0;
    double readPos = 0.0;
    double effSpeed = 1.0;
    // Signed rotor direction, +1 forward / -1 reverse. Crossing speed 0 reverses the
    // playhead; the flip conjugates every rotor state before rotating the other way, which
    // leaves the rendered real signal exactly continuous (see renderSample). This weight is
    // the current sign and is applied to the rotor rotation angle.
    float dirWeight = 1.0f;
    bool  dirInit = false;
    double maxZoneSeconds = 30.0;   // playback look-back horizon (kept stable across re-prepares)
    double lagMax = 0.0;
    int hopCounter = 0;
    // Comb pattern phase (radians), advanced once per hop so L and R share the
    // same notch pattern. It moves the amplitude notches in log-frequency (it is not a rotor
    // phase). Deterministic: reset by resetSynth() and advanced only from hop count / rate / fs.
    float combPhase = 0.0f;
    // Global frame-hold clock. holdHopCount is the number of output hops since the
    // last tick (the period is recomputed from timeQuant and the host tempo in hops each
    // hop, so the average is within half a hop of the requested division and hop-divisor
    // independent); holdActive is false after reset/a disable so the next hold hop is a tick;
    // holdFramesValid gates the first-tick seeding of frameFreqPrev (no bogus ramp from 0).
    // holdTickCount is a test-only tick counter (no audio effect).
    int   holdHopCount = 0;
    bool  holdActive = false;
    bool  holdFramesValid = false;
    int   holdTickCount = 0;
    // Host-referenced hold grid (only used when Params::transportFollow is true): the
    // division index of the current output hop. A change is a tick. holdGridValid is false
    // after a reset/seek or a switch back to free-run, so the next held hop ticks.
    int64_t holdGridIndex = 0;
    bool    holdGridValid = false;

    // Measured births that reclaimed a dying slot (bank full). Diagnostic only.
    uint64_t dyingReclaims = 0;
    // Step-8b shared-pair gate counters (test-only, no audio effect).
    uint64_t imageLockApplied = 0, imageLockSkipped = 0;
    uint64_t imageLockQWarmSkipped = 0;
    uint64_t imageLockRatioHist[10] = {};
    // Per-band (low/mid/high at 150/1000 Hz) coverage of the image lock: rendered peaks per
    // channel, matched pairs, and the pairs the amplitude gate admitted/skipped. Test-only.
    uint64_t imageLockPeaks[2][3] = {};
    uint64_t imageLockMatched[3] = {};
    uint64_t imageLockBandApplied[3] = {};
    uint64_t imageLockBandSkipped[3] = {};
    bool diagImageLockTrace = false;
    ImageLockTraceEvent imageLockWorst;
    std::vector<ImageLockTraceEvent> imageLockWrites;

    int seed = 42;
    int bankSize = kDefaultBankSize;
    // Candidate peak count of the last pickPeaks() call (before the bank cap). Stored per
    // channel by analyseFrame for the offline diagnostic; never read by the audio path.
    int lastPickCount = 0;
    float residual = 0.0f;
    bool closePairTestOff = false;   // offline A/B only, see setClosePairResolutionForTest
    // Diagnostic-only switches, see setDiagClickSwitchesForTest. Never read by a control.
    bool diagNoImageLock = false;
    bool diagNoStereoCouple = false;
    bool diagNoStereoFix = false;
    // Latch of stereoFixApplies(): hysteresis around the playhead correlation so the fix
    // cannot flap at the edge of the content. Reset with the synthesis state.
    bool stereoFixLatched = false;
    bool diagNoLowBand = false;
    bool diagForceLock = false;
    int  diagNearCutExtraBins = 0;
    bool diagHopTap = false;

    RealFFT fft;
    std::vector<float> window, frame, tmp, re, im, m2, selTilt;
    std::vector<uint8_t> tonal;

    std::vector<int> candBin, pkBin, pkSlot, pkBand;
    std::vector<float> candMag, pkMag, pkScore, scoreTmp, pkFreq, pkAmp, pkAmpRaw, pkCr, pkCi;
    std::vector<uint8_t> pkBorn;
    std::vector<float> detune;

    // Clone bookkeeping. pkGhost[j] = 1 marks a peak appended by appendClonePeaks
    // (a free-running clone; step 8 disables its phase lock), 0 = a measured live partial.
    // cloneSrc is the candidate-source scratch for the slot budget; mergePeaks is the
    // ascending-frequency merge buffer (originals + ghosts) copied back into the pk* arrays.
    struct MergePeak { float freq, amp, cr, ci, ampMeas, gate; int bin, band; uint8_t ghost, low;
                       // blur ghost stereo image at its own frequency (R = L * q).
                       float gqr = 1.0f, gqi = 0.0f; uint8_t gqOk = 0;
                       // signed pitch-grid snap offset (semitones) of a measured peak; ghosts
                       // are built from the already-snapped source and keep 0.
                       float gridSemis = 0.0f;
                       // stable per-hop ghost identity for the master/follower image pairing
                       // (-1 for measured/clone peaks). All ghosts of a source collapse onto
                       // one frequency at tension +100 %, so frequency alone cannot pair them.
                       int ghostKey = -1; };
    std::vector<uint8_t> pkGhost;
    // stable ghost identity of each peak (plan index, -1 for a measured/clone peak).
    std::vector<int> pkGhostKey;
    // blur ghost stereo image q (R = L * q), copied to the bank slot each hop.
    std::vector<float> pkGhostQr, pkGhostQi;
    std::vector<uint8_t> pkGhostQOk;
    std::vector<int> cloneSrc;
    std::vector<MergePeak> mergePeaks;
    // Blur-diffusion plan. Channel 0 (the master) fills blurSrc/blurGhost for the
    // sources that receive a cloud this hop; the other channel matches its measured peaks to
    // blurSrc and adopts the SAME ghost frequencies and deterministic phase offsets, so the
    // cloud cannot widen the stereo image. Counts are per source and already fit the bank.
    struct BlurSrc
    {
        float freq = 0.0f;
        float cr = 0.0f, ci = 0.0f;   // master source's measured phasor (collapsed image)
        int first = 0;
        int count = 0;
    };
    struct BlurGhost
    {
        float freq = 0.0f;
        float weight = 0.0f;
        float phi = 0.0f;       // deterministic decorrelation offset (same L/R)
        float sre = 0.0f, sim = 0.0f;   // master's spectral value at freq (for the R image)
    };
    std::vector<BlurSrc> blurSrc;
    std::vector<BlurGhost> blurGhost;
    std::vector<MergePeak> blurCloud;      // emitted ghosts, sorted by frequency
    std::vector<int> blurCount;            // per measured source: ghosts to spawn
    std::vector<int> blurOrder;            // source indices by descending amplitude
    std::vector<int> blurKeySlot;          // this hop's ghost key -> master bank slot
    int nBlurSrc = 0;
    int nBlurGhost = 0;
    // 1 marks a peak injected by the dedicated sub-cut low-band tracker: it renders
    // at the measured amplitude (the global step-5 comp is not applied to it, because its
    // energy lies outside the main frame's compensated band) and the low bins are excluded
    // from the gate's frame-energy reference. 0 for every ordinary/ghost peak, so the
    // default path is untouched.
    std::vector<uint8_t> pkLow;
    // signed pitch-grid snap offset per peak (semitones from the measured frequency). The
    // measured peak is snapped once, before the ghosts/tracking; step 8 uses this to release
    // the phase lock by exactly the amount the snap moved the partial. Ghosts carry 0.
    std::vector<float> pkGridSemis;

    // Bank-cap spectral distribution. quotaBandOf[bin] = octave band index
    // (bands are contiguous bin ranges from kLo up, one octave each). pkKeep[j] = 1 keeps a
    // detected peak in the bank. The peaks that do not fit are measured like a kept
    // peak (refineMeasuredPeak) and their power (0.5 A^2, the ePart/eFrame unit) is summed per
    // band into foldDrop; applyBankFold then scales the band's kept amplitudes by
    // sqrt(1 + foldDrop/foldKeep), so the band's power is exact and no hidden layer exists.
    std::vector<uint8_t> quotaBandOf;
    std::vector<uint8_t> pkKeep;
    std::vector<int> quotaQuota;
    int nQuotaBands = 0;
    std::vector<float> foldDrop;   // per band: dropped model energy this hop
    std::vector<float> foldKeep;   // per band: kept model energy, then the band gain (applyBankFold)
    bool foldActive = false;       // something was dropped this hop (selectBankPeaks)

    // optional sub-cut low-band analyser (see prepareLowBand/LowBand.cpp)
    // The update cadence is kept at a constant TIME (kLowBandUpdateHops hops at the
    // default divisor): Fine analyses twice as often, Coarse half as often in hops.
    int lowUpdateHops = kLowBandUpdateHops;
    int lowN = 0, lowM = 0;
    float lowBinHz = 0.0f;
    int lowKLo = 1, lowKHi = 0;
    RealFFT lowFft;
    std::vector<float> lowWin, lowFrame, lowTmp, lowRe, lowIm, lowMag2;
    // exact-Hann window transform W(+d) table for the long window, used by the
    // two-line least-squares fit. Index i -> d = (i - pairWHalf) * pairWStepBins.
    std::vector<float> pairWRe, pairWIm;
    int pairWHalf = 0;
    float pairWStepBins = kClosePairWStepBins;
    // Stereo-coherent split. The channels are analysed in order, so channel 0 is the
    // MASTER: its confirmed pairs are published here and every other channel ADOPTS the same
    // frequencies (measuring its own phases/amplitudes), so one channel can never split a
    // pair the other leaves merged. This runs on the two-pass speed path too.
    ClosePair sharedPairs[kClosePairMax];
    int nSharedPairs = 0;
    // Stereo coherence of the sub-cut line. The channels are analysed in order (channel 0 is
    // the master), so the master publishes its held line here on every long-window update and
    // the follower adopts only the FREQUENCY, when both channels measured a line at the same
    // place. Presence, amplitude and phase always stay each channel's own.
    bool  sharedLowValid = false;
    float sharedLowHz = 0.0f;

    // Step-4 sub-bin calibration: table inversion of the 3-bin log-parabolic fit
    // against the exact periodic-Hann window response (see Shaping.cpp buildCalibration).
    // N-dependent, rebuilt in allocate(). calibDelta[i] = true offset delta for the
    // pb value -0.5 + i/(kCalibPoints-1); calibGain[i] = |W(0)|/|W(delta)| amplitude correction.
    static constexpr int kCalibPoints = 4096;
    std::vector<float> calibDelta, calibGain;

    // short analysis / coarse bands
    int sN = 256, sM = 128, nEnv = 0;
    float sBinHz = 187.5f;
    RealFFT sfft;
    std::vector<float> swin, sframe, sre, sim;
    std::vector<float> envEdgeHz, envPsrc, envPwet, envGain, kernLut, swr, swi;
    std::vector<int> envLoBin, envHiBin;

    // noise layer / measured residual 
    std::vector<int> bandLoBin, bandHiBin;
    std::vector<float> bandLoHz, bandHiHz;
    int nsN = 256, ringSize = 1024;
    RealFFT nsFFT;
    std::vector<float> nsWin, nsFrame, nsRe, nsIm, nsOut;
    // scratch for the frequency-scaled residual spectrum (pitch/formant follow)
    std::vector<float> nsTmpRe, nsTmpIm;
    std::vector<float> kernRe, kernIm;   // exact discrete Hann transform (residual model)
    // exact periodic-Hann transform W(d)/(N/2) for the LONG window, used by the
    // step-4 pass-1b leakage correction (the residual's kernRe/kernIm are tabulated for nsN).
    std::vector<float> kernNRe, kernNIm;
    // step-4 pass-1b scratch: the model spectrum (bin-indexed), every peak's own lobe at its
    // 3 measurement bins (3 per peak), and the corrected peak parameters (Jacobi output).
    std::vector<float> pkModRe, pkModIm, pkOwnRe, pkOwnIm;
    std::vector<float> pk2Freq, pk2Amp, pk2Cr, pk2Ci;
    // ascending indices of the peaks whose 3 measurement bins can receive a
    // neighbour's (or an image's) leakage; only those are modelled and re-estimated.
    std::vector<int> pkActive;
    std::vector<uint8_t> pkActiveFlag;
    // the second-step sets: the peaks re-estimated (the small resolvable
    // clusters) and the wider build set that can reach their measurement bins.
    std::vector<int> pkRefine, pkBuild2;
    std::vector<uint8_t> pkTightFlag;
    // pre-gate measured partial amplitudes (the residual's model).
    std::vector<float> pkAmpMeas;
    // the measured model envelope (pkFreq, pkAmpMeas of the non-ghost peaks),
    // compacted per hop for the residual's formant follow.
    std::vector<float> envFreq, envAmp;
    // per-peak spectral-gate target gain (step 5), consumed by updateRotors (step 8).
    std::vector<float> pkGateTarget;
    // updateRotors scratch: the per-peak rotor angles and their 8-wide
    // trig results, computed in batches so the 2 fastSinCos + fastAtan2 per peak per hop
    // run through the bit-identical SIMD versions (SpectralMath.h).
    std::vector<float> rotEff, rotAng, rotHop, rotSw, rotCw, rotSp, rotCp, rotDr, rotDi, rotE;
    // Per-peak phase-lock scale for the quantization paths (1.0 = today's lock).
    // The grid detune releases the lock like pitchSemis does, and a held partial fades its
    // lock towards the next latch, so the correction cannot fight the intended frequency.
    std::vector<float> rotLock;

    // Hop-rate partial-frame ring for the spectrograph. Frames are written by the
    // audio thread and read by the message thread under the plugin's engine lock, so the
    // ring itself needs no atomics. Each frame holds the live partials at ~250 Hz wall time;
    // the UI interpolates them at its fixed content-time column grid.
    //
    // The frame stores a bounded per-channel selection (the strongest lines) instead of the
    // whole bank, so the ring stays small at the raised bank cap. The diagnostic hop tap
    // (setHopTapForTest) sizes the lines to the full bank, because the offline per-hop
    // statistics must see every live partial; that path is test-only and never runs in the
    // plugin.
    struct PartialFrame
    {
        double time = 0.0;
        int count = 0;
        PartialFrameLine* lines = nullptr;   // points into the flat storage below
    };
    static constexpr int kPartialFrameCapacity = 192;   // ~0.77 s at 250 Hz
    static constexpr int kPartialFrameDisplayLines = 512;   // per channel
    std::unique_ptr<PartialFrame[]> partialFrames;
    std::unique_ptr<PartialFrameLine[]> partialFrameLines;   // flat: capacity x line cap
    int partialFrameLineCap = 0;          // lines per frame (channels x per-channel cap)
    int partialFrameLinesPerChannel = 0;  // display selection cap, or kMaxPartials for the tap
    std::vector<PartialFrameLine> publishScratch;   // display-selection scratch (audio thread)
    uint64_t partialFrameWrite = 0;
    uint64_t partialSeekFrame = 0;   // the write index at the last seek (see getPartialFrameSeekCursor)
    uint64_t partialFrameHop = 0;
    int partialFrameStride = 1;
    uint64_t partialEpoch = 1;
    bool partialEpochIsSeek = false;

    std::unique_ptr<Channel> chan[kMaxChannels];

    // The FFT-size change built by buildFftChange and swapped in by
    // commitFftChange() (see the API comment above). Null when nothing is pending.
    std::unique_ptr<SpectralEngine> pending;
};

} // namespace ss
