#include "PluginProcessor.h"
#ifdef SPECTRALSTRETCH_UI
#include "web_display.h"
#endif
#ifndef SPECTRALSTRETCH_HEADLESS
#include "UiEditor.h"
#endif

#include <algorithm>
#include <cmath>

const char* SpectralStretchAudioProcessor::version = "7.0.0";
const juce::StringArray SpectralStretchAudioProcessor::bankSizeChoices { "2", "4", "8", "16", "32", "64", "128", "256", "512", "1024", "2048" };

namespace
{
    // Transparent below the knee, smoothly saturates towards +-1 above it.
    inline float softLimit (float x) noexcept
    {
        constexpr float knee = 0.95f;
        constexpr float room = 1.0f - knee;
        const float a = std::fabs (x);
        if (a <= knee) return x;
        return std::copysign (knee + room * std::tanh ((a - knee) / room), x);
    }

    constexpr double kSmoothSeconds = 0.02;
    constexpr double kEnableFadeSeconds = 0.015;
    // Transport pause/stop: the wet path fades to silence over this
    // long; a start/locate snaps first and fades back in over the same time.
    constexpr double kTransportFadeSeconds = 0.05;
    // The engine's playback look-back horizon (SpectralEngine::prepare's
    // maxZoneSeconds default). The waveform shows the WHOLE used history
    // up to this horizon - no zoom window.
    constexpr double kEngineMaxZoneSeconds = 30.0;

    // FFT-size choice table. Auto (index 4) maps to 0 == "Auto" and keeps the old
    // saved-state index, so appending 16384/32768 does not change what an old state selects.
    constexpr int kFftSizes[] = { 1024, 2048, 4096, 8192, 0, 16384, 32768 };
    constexpr int kFftChoiceCount = static_cast<int> (sizeof (kFftSizes) / sizeof (kFftSizes[0]));

    inline int fftSizeForIndex (int index)
    {
        return (index >= 0 && index < kFftChoiceCount) ? kFftSizes[index] : 0;
    }

    // Hop divisor choice: Fine N/64, Normal N/32 (the engine default), Coarse N/16.
    constexpr int kHopDivisors[] = { 64, 32, 16 };
    constexpr int kHopChoiceCount = static_cast<int> (sizeof (kHopDivisors) / sizeof (kHopDivisors[0]));

    inline int hopDivisorForIndex (int index)
    {
        return (index >= 0 && index < kHopChoiceCount) ? kHopDivisors[index]
                                                        : ss::SpectralEngine::kHopDivisor;
    }

    // Display-only value formatting. These lambdas only feed
    // AudioProcessorParameter::getText()/getCurrentValueAsText(); they never
    // touch the value, range, default, or the engine. Trailing zeros are
    // trimmed so 100.0 % reads as "100 %" and 0.0 st as "0.0 st" (the unit
    // table wants one decimal for semitones).
    inline juce::String plainNumber (float v, int decimals)
    {
        auto s = juce::String (v, decimals);
        if (s.containsChar ('.'))
        {
            s = s.trimCharactersAtEnd ("0");
            s = s.trimCharactersAtEnd (".");
        }
        return s == "-0" ? juce::String ("0") : s;
    }

    inline juce::String signedNumber (float v, int decimals)
    {
        const auto s = plainNumber (std::abs (v), decimals);
        if (v < 0.0f) return "-" + s;
        if (v > 0.0f) return "+" + s;
        return s;
    }

    // Fixed decimals (no trailing-zero trimming): semitones and gain keep
    // the "0.0 st" / "+12.0 st" / "0.0 dB" shape from the unit table.
    inline juce::String signedFixed (float v, int decimals)
    {
        const auto s = juce::String (std::abs (v), decimals);
        if (v < 0.0f) return "-" + s;
        if (v > 0.0f) return "+" + s;
        return s;
    }

    inline juce::String percentText (float v)        { return plainNumber (v, 1) + " %"; }
    inline juce::String signedPercentText (float v)  { return signedNumber (v, 1) + " %"; }
    inline juce::String semitoneText (float v)       { return signedFixed (v, 1) + " st"; }
    inline juce::String decibelText (float db)       { return juce::String (db, 1) + " dB"; }

    inline juce::String cutoffText (float linearGain)
    {
        if (linearGain <= 0.0f)
            return "Off";
        return decibelText (juce::Decibels::gainToDecibels (linearGain, -100.0f));
    }

    inline juce::String limiterText (float db)
    {
        if (db >= -0.05f)
            return "Off";
        return decibelText (db);
    }

    inline juce::String releaseText (float value)
    {
        // The engine's one exponential curve (releaseSeconds) supplies the seconds,
        // so the displayed value and the audio time constant cannot disagree.
        return juce::String (ss::releaseSeconds (value), 2) + " s";
    }

    inline juce::String tiltText (float value)
    {
        // The engine applies a power law amplitude^(6.02 * value), i.e. the
        // equivalent slope in dB per octave.
        return juce::String (6.02f * value, 1) + " dB/oct";
    }

    // Typed text back to a value, in the unit the text functions above display, for the
    // parameters whose stored value is not the number shown (a host's value entry).
    inline bool isOff (const juce::String& text) { return text.trim().equalsIgnoreCase ("off"); }

    inline float cutoffFromText (const juce::String& text)
    {
        return isOff (text) ? 0.0f : juce::jlimit (0.0f, 1.0f, juce::Decibels::decibelsToGain (text.getFloatValue(), -100.0f));
    }

    inline float releaseFromText (const juce::String& text)
    {
        const float seconds = juce::jlimit (0.0f, ss::kReleaseMaxSecs, text.getFloatValue());
        return std::log (seconds / ss::kReleaseMaxSecs * (std::exp (ss::kReleaseCurveA) - 1.0f) + 1.0f) / ss::kReleaseCurveA;
    }

    inline int holdFromText (const juce::String& text)
    {
        if (isOff (text)) return 0;
        // "1/8" or "8": the denominator of the binary note value, 1/1 at index 12
        const auto denominator = text.containsChar ('/') ? text.fromFirstOccurrenceOf ("/", false, false).getFloatValue()
                                                         : text.getFloatValue();
        if (! (denominator >= 1.0f)) return 0;
        return juce::jlimit (1, ss::kHoldDivisions, ss::kHoldDivisions - juce::roundToInt (std::log2 (denominator)));
    }
}

//==============================================================================
SpectralStretchAudioProcessor::SpectralStretchAudioProcessor()
    : AudioProcessor (BusesProperties()
                          .withInput ("Input", juce::AudioChannelSet::stereo(), true)
                          .withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
      apvts (*this, nullptr, "PARAMETERS", createParameterLayout())
{
    enabledParam   = apvts.getRawParameterValue ("enabled");
    speedParam     = apvts.getRawParameterValue ("speed");
    pitchParam     = apvts.getRawParameterValue ("pitch");
    formantParam   = apvts.getRawParameterValue ("formantSemis");
    cloneAmountParam = apvts.getRawParameterValue ("cloneAmount");
    cloneShiftParam  = apvts.getRawParameterValue ("cloneShift");
    cloneSpreadParam = apvts.getRawParameterValue ("cloneSpread");
    refractorParam = apvts.getRawParameterValue ("refractor");
    seedParam      = apvts.getRawParameterValue ("seed");
    bankSizeParam  = apvts.getRawParameterValue ("bankSize");
    mixParam       = apvts.getRawParameterValue ("mix");
    gainParam      = apvts.getRawParameterValue ("gain");
    residualParam  = apvts.getRawParameterValue ("residual");
    fftSizeParam     = apvts.getRawParameterValue ("fftSize");
    hopSizeParam     = apvts.getRawParameterValue ("hopSize");
    interpolationModeParam   = apvts.getRawParameterValue ("interpolationMode");
    pitchQuantParam  = apvts.getRawParameterValue ("pitchQuant");
    timeQuantParam   = apvts.getRawParameterValue ("timeQuant");
    releaseParam     = apvts.getRawParameterValue ("release");
    pluckAmountParam = apvts.getRawParameterValue ("pluckAmount");
    pluckCurveParam  = apvts.getRawParameterValue ("pluckCurve");
    cutoffParam      = apvts.getRawParameterValue ("cutoff");
    balanceParam     = apvts.getRawParameterValue ("balance");
    combSweepParam   = apvts.getRawParameterValue ("combSweep");
    combNotchesParam = apvts.getRawParameterValue ("combNotches");
    combRateParam    = apvts.getRawParameterValue ("combRate");
    blurAmountParam  = apvts.getRawParameterValue ("blurAmount");
    blurWidthParam   = apvts.getRawParameterValue ("blurWidth");
    blurTensionParam = apvts.getRawParameterValue ("blurTension");
    spectralTiltParam = apvts.getRawParameterValue ("spectralTilt");
    phaseDecorrelationParam  = apvts.getRawParameterValue ("phaseDecorrelation");
    sineLimiterThresholdParam = apvts.getRawParameterValue ("sineLimiterThreshold");
    freeRunningParam = apvts.getRawParameterValue ("freeRunning");
    resetPlayheadParam = apvts.getRawParameterValue ("resetPlayhead");
}

juce::AudioProcessorValueTreeState::ParameterLayout SpectralStretchAudioProcessor::createParameterLayout()
{
    std::vector<std::unique_ptr<juce::RangedAudioParameter>> params;

    params.push_back (std::make_unique<juce::AudioParameterBool> (
        juce::ParameterID { "enabled", 1 }, "Enabled", true));

    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "speed", 1 }, "Speed (%)",
        juce::NormalisableRange<float> (-400.0f, 400.0f, 0.1f), 100.0f,
        juce::AudioParameterFloatAttributes().withLabel ("%")
            .withStringFromValueFunction ([] (float v, int) { return percentText (v); })));

    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "pitch", 1 }, "Pitch",
        juce::NormalisableRange<float> (-24.0f, 24.0f, 0.01f), 0.0f,
        juce::AudioParameterFloatAttributes().withLabel ("st")
            .withStringFromValueFunction ([] (float v, int) { return semitoneText (v); })));

    // Formant: a spectral-ENVELOPE warp, not a frequency shift. Every partial
    // keeps its measured frequency (the note/pitch is unchanged); its amplitude is taken
    // from the envelope sampled at f / 2^(formantSemis/12), so the formant peaks move while
    // the pitch stays put. Independently composed with Pitch (pitch and formant do not
    // cancel); deliberately distinct from Tilt (a broad amplitude slope).
    // 0 = exact no-op code path (the warp is skipped entirely).
    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "formantSemis", 1 }, "Formant",
        juce::NormalisableRange<float> (-12.0f, 12.0f, 0.01f), 0.0f,
        juce::AudioParameterFloatAttributes().withLabel ("st")
            .withStringFromValueFunction ([] (float v, int) { return semitoneText (v); })));

    // Harmonic cloning / Harmonizer: duplicate the live partial set at a fixed
    // shift with a per-clone amplitude (Clone %) and a small seeded per-clone detune
    // (Spread %), so the copies do not stack in phase. Clone 0 % = exact no-op; Shift is
    // inert while Clone is 0. Shift default +12 st (octave-up "chime"); Spread default 15 %.
    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "cloneAmount", 1 }, "Clone (%)",
        juce::NormalisableRange<float> (0.0f, 100.0f, 0.1f), 0.0f,
        juce::AudioParameterFloatAttributes().withLabel ("%")
            .withStringFromValueFunction ([] (float v, int) { return percentText (v); })));

    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "cloneShift", 1 }, "Clone Shift (st)",
        juce::NormalisableRange<float> (-24.0f, 24.0f, 0.1f), 12.0f,
        juce::AudioParameterFloatAttributes().withLabel ("st")
            .withStringFromValueFunction ([] (float v, int) { return semitoneText (v); })));

    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "cloneSpread", 1 }, "Clone Spread (%)",
        juce::NormalisableRange<float> (0.0f, 100.0f, 1.0f), 15.0f,
        juce::AudioParameterFloatAttributes().withLabel ("%")
            .withStringFromValueFunction ([] (float v, int) { return percentText (v); })));

    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "refractor", 1 }, "Refractor",
        juce::NormalisableRange<float> (0.0f, 100.0f, 0.1f), 0.0f,
        juce::AudioParameterFloatAttributes().withLabel ("%")
            .withStringFromValueFunction ([] (float v, int) { return percentText (v); })));

    params.push_back (std::make_unique<juce::AudioParameterInt> (
        juce::ParameterID { "seed", 1 }, "Seed", 0, 999999, 42));

    params.push_back (std::make_unique<juce::AudioParameterChoice> (
        juce::ParameterID { "bankSize", 1 }, "Bank Size", bankSizeChoices, 8)); // index 8 -> 512 (default); 1024/2048 appended after

    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "mix", 1 }, "Mix",
        juce::NormalisableRange<float> (0.0f, 100.0f, 0.1f), 100.0f,
        juce::AudioParameterFloatAttributes().withLabel ("%")
            .withStringFromValueFunction ([] (float v, int) { return percentText (v); })));

    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "gain", 1 }, "Gain",
        juce::NormalisableRange<float> (-24.0f, 24.0f, 0.1f), 0.0f,
        juce::AudioParameterFloatAttributes().withLabel ("dB")
            .withStringFromValueFunction ([] (float v, int) { return signedFixed (v, 1) + " dB"; })));

    // New: adds band-shaped noise for everything the sine bank does not cover.
    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "residual", 1 }, "Residual (%)",
        juce::NormalisableRange<float> (0.0f, 100.0f, 0.1f), 0.0f,
        juce::AudioParameterFloatAttributes().withLabel ("%")
            .withStringFromValueFunction ([] (float v, int) { return percentText (v); })));

    // 16384/32768 added (32768 = the reference's maximum stable size). Auto stays
    // at index 4 so old saved states keep their meaning: 0-3 = 1024..8192, 4 = Auto,
    // 5 = 16384, 6 = 32768.
    params.push_back (std::make_unique<juce::AudioParameterChoice> (
        juce::ParameterID { "fftSize", 1 }, "FFT Size",
        juce::StringArray { "1024", "2048", "4096", "8192", "Auto", "16384", "32768" }, 4));

    // Analysis hop divisor. Normal (N/32) is index 1 and is exactly the original
    // hop, so the default render and the golden baseline are unchanged. Fine analyses twice
    // as often (shorter latency, more CPU); Coarse half as often. A change is a host PDC jump
    // (latency = M + hop), applied by the message-thread timer like an FFT-size change.
    params.push_back (std::make_unique<juce::AudioParameterChoice> (
        juce::ParameterID { "hopSize", 1 }, "Hop Size",
        juce::StringArray { "Fine", "Normal", "Coarse" }, 1));

    // The ID stays `interpolationMode` for preset compatibility, but the control is
    // the per-partial pitch INTERPOLATION. Hold (index 0) is the original behaviour ("each
    // hop holds the average of the two bracketing measurements"). Older presets stored a
    // four-item list (0 Step, 1 Hold, 2 Glide, 3 Smooth); setStateInformation remaps that
    // index to this three-item list (0 Hold, 1 Linear, 2 Cubic). The analysis-frame
    // resampling is not user-facing: processBlock always passes Interp::cubic to the engine.
    params.push_back (std::make_unique<juce::AudioParameterChoice> (
        juce::ParameterID { "interpolationMode", 1 }, "Interpolation",
        juce::StringArray { "Hold", "Linear", "Cubic" }, 0));

    // Pitch grid: a 0..100 % EXPONENTIAL dial that pixelates the
    // rendered pitch onto a grid anchored at A4 (440 Hz). 0 % is the exact no-op default (the
    // grid block is skipped). Higher = coarser: divisions per octave fall from ~240 (5-cent
    // pixels) to 1 (octaves) at 100 %; the engine mapping lives in pitchQuantDivisions()
    // (SpectralEngine.h). Together with the time hold it makes Interpolation audible. A preset
    // saved before stores the old choice index (0..4) as the dial's value, i.e. 0..4 %
    // (effectively off): reset the dial after loading an old preset (beta migration, documented).
    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "pitchQuant", 1 }, "Pitch Grid (%)",
        juce::NormalisableRange<float> (0.0f, 100.0f, 0.1f), 0.0f,
        juce::AudioParameterFloatAttributes().withLabel ("%")
            .withStringFromValueFunction ([] (float v, int) { return percentText (v); })));

    // Hold: the global frame hold is a musical time division of the host tempo.
    // Index 0 = Off (exact no-op); 1..12 = 1/2048 .. 1/1 (binary note values, a whole note is
    // four beats). An AudioParameterInt keeps a rotary dial in the editor and the value text
    // shows the division. The engine reads the index and the BPM, not seconds.
    params.push_back (std::make_unique<juce::AudioParameterInt> (
        juce::ParameterID { "timeQuant", 1 }, "Hold", 0, ss::kHoldDivisions, 0,
        juce::AudioParameterIntAttributes().withStringFromValueFunction ([] (int v, int) {
            static const char* names[] = { "Off", "1/2048", "1/1024", "1/512", "1/256",
                                           "1/128", "1/64", "1/32", "1/16", "1/8",
                                           "1/4", "1/2", "1/1" };
            return juce::String (names[juce::jlimit (0, ss::kHoldDivisions, v)]);
        }).withValueFromStringFunction ([] (const juce::String& t) { return holdFromText (t); })));

    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "release", 1 }, "Partial Release",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.01f), 0.0f,
        juce::AudioParameterFloatAttributes().withLabel ("s")
            .withStringFromValueFunction ([] (float v, int) { return releaseText (v); })
            .withValueFromStringFunction ([] (const juce::String& t) { return releaseFromText (t); })));

    // Pluck / per-harmonic decay (report §2.7): the partial release time becomes a
    // function of the partial's rank. Fade (tau = release/(1+a*h)) makes the high
    // partials decay first ("bright then dull", a struck string); Linger
    // (tau = release*(1+3a*min(h,8)/8)) lets them ring longer. It SHAPES an existing
    // release (release 0 = the v4 one-hop ramp = no effect). Amount 0 = exact no-op;
    // Highs is inert while Amount is 0.
    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "pluckAmount", 1 }, "Pluck (%)",
        juce::NormalisableRange<float> (0.0f, 100.0f, 1.0f), 0.0f,
        juce::AudioParameterFloatAttributes().withLabel ("%")
            .withStringFromValueFunction ([] (float v, int) { return percentText (v); })));
    params.push_back (std::make_unique<juce::AudioParameterChoice> (
        juce::ParameterID { "pluckCurve", 1 }, "Highs",
        juce::StringArray { "Fade", "Linger" }, 0));

    // Spectral gate (SpectralSuite-style): replaces the old floor + loudness
    // gates. Cutoff 0 = OFF (exact no-op; the reference's 0.6 is deliberately not used so the
    // fork's default is transparent). Displayed in dB, skew 2 like the reference slider.
    // The gate law (applied as a smeared per-partial gain, never as a peak removal):
    //   amplitude >= cutoff^10 -> * balance^3 ; amplitude < 0.6*cutoff -> * (1-balance)^4 ;
    //   the narrow zone in between -> 0 (only reachable near cutoff 1).
    // Balance 100 % (the default) is a hard spectral cutoff: strong * 1, weak * 0.
    {
        juce::NormalisableRange<float> cutoffRange (0.0f, 1.0f, 0.0f, 2.0f, true);   // skew 2
        params.push_back (std::make_unique<juce::AudioParameterFloat> (
            juce::ParameterID { "cutoff", 1 }, "Cutoff",
            cutoffRange, 0.0f,
            juce::AudioParameterFloatAttributes().withLabel ("dB")
                .withStringFromValueFunction ([] (float v, int) { return cutoffText (v); })
                .withValueFromStringFunction ([] (const juce::String& t) { return cutoffFromText (t); })));
    }
    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "balance", 1 }, "Weak/Strong Balance",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.0f), 1.0f,
        juce::AudioParameterFloatAttributes().withLabel ("%")
            .withStringFromValueFunction ([] (float v, int) { return percentText (v * 100.0f); })
            .withValueFromStringFunction ([] (const juce::String& t) { return t.getFloatValue() / 100.0f; })));

    // Spectral comb: a per-partial AMPLITUDE notch pattern that is
    // a function of each partial's frequency (gain = 1 - depth*0.5*(1 - cos(...))). Sweep =
    // depth (0 % = exact no-op); Notches = pattern cycles per octave (1..16); Rate moves the
    // pattern (0 = static). Partials near the notches are attenuated and the rest pass; it is
    // a pure gain, so it shifts no frequency and creates no ring-mod sidebands.
    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "combSweep", 1 }, "Comb Sweep (%)",
        juce::NormalisableRange<float> (0.0f, 100.0f, 1.0f), 0.0f,
        juce::AudioParameterFloatAttributes().withLabel ("%")
            .withStringFromValueFunction ([] (float v, int) { return percentText (v); })));
    params.push_back (std::make_unique<juce::AudioParameterInt> (
        juce::ParameterID { "combNotches", 1 }, "Comb Notches", 1, 16, 2));
    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "combRate", 1 }, "Comb Rate (Hz)",
        juce::NormalisableRange<float> (0.0f, 10.0f, 0.05f), 0.0f,
        juce::AudioParameterFloatAttributes().withLabel ("Hz")
            .withStringFromValueFunction ([] (float v, int) { return juce::String (v, 2) + " Hz"; })));

    // Harmonic blur (report §2.6): distribute each partial's energy across a cloud of
    // tracked ghost partials, with a power-preserving linear energy ramp (so wider clouds
    // fall off towards the source's noise floor). Blur 0 % = exact no-op (Width/Tension
    // inert). Width is even-only 2..8 (2/4/6/8 harmonics); Tension converges the cloud
    // symmetrically (0 = symmetric, +100 % = collapsed onto the source, -100 % = widest).
    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "blurAmount", 1 }, "Blur (%)",
        juce::NormalisableRange<float> (0.0f, 100.0f, 1.0f), 0.0f,
        juce::AudioParameterFloatAttributes().withLabel ("%")
            .withStringFromValueFunction ([] (float v, int) { return percentText (v); })));
    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "blurWidth", 1 }, "Blur Width (harmonics)",
        juce::NormalisableRange<float> (2.0f, 8.0f, 2.0f), 2.0f,
        juce::AudioParameterFloatAttributes()
            .withStringFromValueFunction ([] (float v, int) { return juce::String (juce::roundToInt (v)); })));
    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "blurTension", 1 }, "Blur Tension",
        juce::NormalisableRange<float> (-1.0f, 0.9999f, 0.01f), 0.0f,
        juce::AudioParameterFloatAttributes().withLabel ("%")
            .withStringFromValueFunction ([] (float v, int) { return signedPercentText (v * 100.0f); })
            .withValueFromStringFunction ([] (const juce::String& t) { return t.getFloatValue() / 100.0f; })));

    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "spectralTilt", 1 }, "Spectral Tilt",
        juce::NormalisableRange<float> (-2.0f, 2.0f, 0.01f), 0.0f,
        juce::AudioParameterFloatAttributes().withLabel ("dB/oct")
            .withStringFromValueFunction ([] (float v, int) { return tiltText (v); })
            .withValueFromStringFunction ([] (const juce::String& t) { return t.getFloatValue() / 6.02f; })));

    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "phaseDecorrelation", 1 }, "Phase Decorrelation",
        juce::NormalisableRange<float> (0.0f, 100.0f, 0.1f), 0.0f,
        juce::AudioParameterFloatAttributes().withLabel ("%")
            .withStringFromValueFunction ([] (float v, int) { return percentText (v); })));

    // (29 / 37) range capped at -96 dB. The knee is hard with a 0.1x threshold floor;
    // the dB value also sets the depth: the limited shape is blended progressively
    // toward the measured amplitude, and one global makeup restores the total partial energy
    // (no per-band makeup, so every partial is capped to the same ceiling), so the
    // control is monotone/audible across the whole range.
    // 0 dB = off (exact no-op); step 0.1 unchanged.
    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        juce::ParameterID { "sineLimiterThreshold", 1 }, "Sine Limiter (dB)",
        juce::NormalisableRange<float> (-96.0f, 0.0f, 0.1f), 0.0f,
        juce::AudioParameterFloatAttributes().withLabel ("dB")
            .withStringFromValueFunction ([] (float v, int) { return limiterText (v); })));

    // Host transport follow. Default false: start/locate snaps the
    // playhead to the latest input and pause/stop fades the wet path to silence.
    // true = the old escape hatch: ignore the host transport entirely and keep
    // free-running through the input history.
    params.push_back (std::make_unique<juce::AudioParameterBool> (
        juce::ParameterID { "freeRunning", 1 }, "Free Running", false));

    // Momentary seek trigger for the waveform header's RESET control. The
    // parameter is automatable and triggers on a 0.5 crossing in either direction;
    // the value itself is not a continuous setting, so the default is a no-op.
    params.push_back (std::make_unique<juce::AudioParameterBool> (
        juce::ParameterID { "resetPlayhead", 1 }, "Reset Playhead", false));

    return { params.begin(), params.end() };
}

juce::String SpectralStretchAudioProcessor::getParameterTooltip (const juce::String& parameterID)
{
    // One-line ASCII tooltips, display metadata only (the editor sets these on
    // each control/label). Every line is short enough for the editor's
    // TooltipWindow and names how the control acts on the tracked sine
    // partials. No ID/range/default change.
    if (parameterID == "enabled")                return "Master enable; off bypasses the partial bank and passes the dry signal.";
    if (parameterID == "speed")                  return "Speed: moves the playhead through the input; every partial follows at this rate (100 = original).";
    if (parameterID == "pitch")                  return "Pitch: shifts every tracked partial in semitones.";
    if (parameterID == "formantSemis")           return "Formant: moves the partials' spectral envelope in semitones; their pitch stays.";
    if (parameterID == "refractor")              return "Refractor: detunes partials by a seeded per-slot amount (%).";
    if (parameterID == "release")                return "Release: exponential decay time; it also holds a partial after its peak disappears.";
    if (parameterID == "pluckAmount")            return "Pluck: rank-dependent extra decay; higher partials fade faster as depth rises.";
    if (parameterID == "pluckCurve")             return "Highs: rank-dependent exponential decay per partial. Fade: highs die first. Linger: highs ring longer.";
    if (parameterID == "residual")               return "Residual: the measured noise left after the sine partials are removed (%).";
    if (parameterID == "phaseDecorrelation")     return "Phase Decorr: randomises each partial's phase across the stereo field (%).";
    if (parameterID == "cloneAmount")            return "Clone: adds harmonic copies of each partial at the set level (%).";
    if (parameterID == "cloneShift")             return "Clone Shift: transposes the cloned partials in semitones.";
    if (parameterID == "cloneSpread")            return "Clone Spread: seeded detune of the cloned partials (%).";
    if (parameterID == "combSweep")              return "Comb: attenuates partials at moving spectral notches (0 = off).";
    if (parameterID == "combNotches")            return "Comb Notches: notch spacing in cycles per octave across the partials.";
    if (parameterID == "combRate")               return "Comb Rate: moves the notch pattern across the partials in Hz (0 = static).";
    if (parameterID == "blurAmount")             return "Blur: spawns detuned ghost partials around each source (%).";
    if (parameterID == "blurWidth")              return "Blur Width: 2, 4, 6 or 8 ghost partials per source; higher ghosts are quieter.";
    if (parameterID == "blurTension")            return "Tension: pulls ghost partials toward the source; 0 = symmetric, 100 = collapsed (capped at 99.99 %).";
    if (parameterID == "cutoff")                 return "Cutoff: spectral gate on the partials; Off at 0, otherwise dB.";
    if (parameterID == "balance")                return "Balance: weak/strong split of the gated partials; 100 % passes the strong side only.";
    if (parameterID == "spectralTilt")           return "Tilt: tilts partial level by dB per octave.";
    if (parameterID == "sineLimiterThreshold")   return "Limiter: caps each partial inside a band; 0 dB = off, deeper = flatter.";
    if (parameterID == "bankSize")               return "Bank: maximum number of sine partials tracked at once (2...2048; default 512).";
    if (parameterID == "fftSize")                return "FFT: analysis window; Auto follows the sample rate to resolve the partials.";
    if (parameterID == "hopSize")                return "Hop: analysis update rate; Fine tracks partials smoothest, Coarse is lightest CPU.";
    if (parameterID == "interpolationMode")      return "Interpolation: how each partial's measured value moves between analysis frames.";
    if (parameterID == "pitchQuant")             return "Grid: pixelates every partial's pitch. 0 % = off, higher = coarser, 100 % = octaves.";
    if (parameterID == "timeQuant")              return "Hold: freezes the partial analysis at a musical division; 1/1 = whole note, Off = per hop.";
    if (parameterID == "seed")                   return "Seed: determinism seed for per-partial clone spread and phase decorrelation.";
    if (parameterID == "freeRunning")            return "Free Run: ignores the host transport and keeps tracking the input history for the partials (default off).";
    if (parameterID == "resetPlayhead")          return "Reset: seeks the playhead to the latest input so every partial re-anchors there; automate a 0.5 crossing.";
    if (parameterID == "mix")                    return "Mix: dry/wet blend of the synthesised partials against the dry signal (%).";
    if (parameterID == "gain")                   return "Gain: output level in dB applied after the partial bank and residual.";
    return {};
}

//==============================================================================
void SpectralStretchAudioProcessor::prepareToPlay (double sampleRate, int)
{
    preparedChannels = juce::jlimit (1, 2, getTotalNumInputChannels());

    const int fftIndex = static_cast<int> (fftSizeParam->load() + 0.5f);
    const int fftSize = fftSizeForIndex (fftIndex);   // 0 == "Auto"
    const int hopIndex = juce::jlimit (0, kHopChoiceCount - 1,
                                       static_cast<int> (hopSizeParam->load() + 0.5f));
    {
        juce::ScopedLock lock (engineLock);
        preparedSampleRate = sampleRate;
        engine.prepare (sampleRate, preparedChannels, fftSize, kEngineMaxZoneSeconds,
                        hopDivisorForIndex (hopIndex));
        partialFrameCursor = 0;
        partialEpochSeen = 0;
    }
    appliedFftIndex = juce::jlimit (0, kFftChoiceCount - 1, fftIndex);
    appliedHopIndex = hopIndex;
    setLatencySamples (engine.getLatencySamples());
    prepared = true;
    startTimer (50);   // message-thread watch for mid-playback FFT-size changes

    // fresh UI waveform history for this sample rate; no audio
    // path effect (UI-only, lock-free atomics). The cleared history is the
    // warming signal by itself, so no extra hold is needed here.
    uiHistory.prepare (sampleRate, kEngineMaxZoneSeconds);
    uiWarmUntilWrite.store (0, std::memory_order_release);
    uiResetEpoch.fetch_add (1, std::memory_order_release);
    uiDataRevision.fetch_add (1, std::memory_order_release);   // invalidate the UI caches

    const bool isEnabled = enabledParam->load() > 0.5f;

    speedSmoothed.reset (sampleRate, kSmoothSeconds);
    pitchSmoothed.reset (sampleRate, kSmoothSeconds);
    formantSmoothed.reset (sampleRate, kSmoothSeconds);
    cloneAmountSmoothed.reset (sampleRate, kSmoothSeconds);
    cloneShiftSmoothed.reset (sampleRate, kSmoothSeconds);
    cloneSpreadSmoothed.reset (sampleRate, kSmoothSeconds);
    refractorSmoothed.reset (sampleRate, kSmoothSeconds);
    mixSmoothed.reset (sampleRate, kSmoothSeconds);
    enableSmoothed.reset (sampleRate, kEnableFadeSeconds);
    gainSmoothed.reset (sampleRate, kSmoothSeconds);
    releaseSmoothed.reset (sampleRate, kSmoothSeconds);
    pluckAmountSmoothed.reset (sampleRate, kSmoothSeconds);
    cutoffSmoothed.reset (sampleRate, kSmoothSeconds);
    balanceSmoothed.reset (sampleRate, kSmoothSeconds);
    combSweepSmoothed.reset (sampleRate, kSmoothSeconds);
    combRateSmoothed.reset (sampleRate, kSmoothSeconds);
    blurAmountSmoothed.reset (sampleRate, kSmoothSeconds);
    blurTensionSmoothed.reset (sampleRate, kSmoothSeconds);
    spectralTiltSmoothed.reset (sampleRate, kSmoothSeconds);
    phaseDecorrelationSmoothed.reset (sampleRate, kSmoothSeconds);
    sineLimiterThresholdSmoothed.reset (sampleRate, kSmoothSeconds);
    wetGateSmoothed.reset (sampleRate, kTransportFadeSeconds);
    wetGateSmoothed.setCurrentAndTargetValue (1.0f);   // free-run / no transport
    transportWasPlaying = false;
    transportHasPlayed = false;
    transportHasPosition = false;
    transportLastSamples = 0;
    transportFollowing.store (false, std::memory_order_relaxed);
    // Seed the edge memory from the restored value: loading a state whose
    // Reset Playhead was left at 1 must not seek before automation moves it.
    resetPlayheadLast = resetPlayheadParam->load() > 0.5f;

    speedSmoothed.setCurrentAndTargetValue (speedParam->load() * 0.01f);
    pitchSmoothed.setCurrentAndTargetValue (pitchParam->load());
    formantSmoothed.setCurrentAndTargetValue (formantParam->load());
    cloneAmountSmoothed.setCurrentAndTargetValue (cloneAmountParam->load() * 0.01f);
    cloneShiftSmoothed.setCurrentAndTargetValue (cloneShiftParam->load());
    cloneSpreadSmoothed.setCurrentAndTargetValue (cloneSpreadParam->load() * 0.01f);
    refractorSmoothed.setCurrentAndTargetValue (refractorParam->load() * 0.01f);
    mixSmoothed.setCurrentAndTargetValue (mixParam->load() * 0.01f);
    enableSmoothed.setCurrentAndTargetValue (isEnabled ? 1.0f : 0.0f);
    gainSmoothed.setCurrentAndTargetValue (juce::Decibels::decibelsToGain (gainParam->load()));
    releaseSmoothed.setCurrentAndTargetValue (releaseParam->load());
    pluckAmountSmoothed.setCurrentAndTargetValue (pluckAmountParam->load() * 0.01f);
    cutoffSmoothed.setCurrentAndTargetValue (cutoffParam->load());
    balanceSmoothed.setCurrentAndTargetValue (balanceParam->load());
    combSweepSmoothed.setCurrentAndTargetValue (combSweepParam->load() * 0.01f);
    combRateSmoothed.setCurrentAndTargetValue (combRateParam->load());
    blurAmountSmoothed.setCurrentAndTargetValue (blurAmountParam->load() * 0.01f);
    blurTensionSmoothed.setCurrentAndTargetValue (blurTensionParam->load());
    spectralTiltSmoothed.setCurrentAndTargetValue (spectralTiltParam->load());
    phaseDecorrelationSmoothed.setCurrentAndTargetValue (phaseDecorrelationParam->load() * 0.01f);
    sineLimiterThresholdSmoothed.setCurrentAndTargetValue (juce::Decibels::decibelsToGain (sineLimiterThresholdParam->load()));

    synthRunning = false;
}

void SpectralStretchAudioProcessor::releaseResources()
{
    prepared = false;
    stopTimer();
}

// Message-thread side of an FFT-size change: re-prepares the engine WITHOUT touching the
// input history or the playhead (reprepare() keeps both; a plain prepare() would wipe them).
// The expensive part (the sub-bin calibration table + FFT tables + buffers,
// measured ~22 ms at N = 32768 on the optimized build) is built here with NO lock held, so
// audio keeps running; the audio thread is excluded only for commitFftChange(), which copies
// the recent history and swaps the state in (measured 0.65 ms for a full 35 s history; the
// stall used to be the full 67-69 ms because the build ran inside this lock).
void SpectralStretchAudioProcessor::timerCallback()
{
    if (! prepared)
        return;

    const int index = static_cast<int> (fftSizeParam->load() + 0.5f);
    if (index < 0 || index >= kFftChoiceCount)
        return;
    const int hopIndex = juce::jlimit (0, kHopChoiceCount - 1,
                                       static_cast<int> (hopSizeParam->load() + 0.5f));

    // Rebuild when the APPLIED FFT size OR hop divisor differs from the parameters.
    // A hop change is a host PDC jump exactly like an FFT-size change (latency = M + hop).
    const bool fftChanged = index != appliedFftIndex;
    const bool hopChanged = hopIndex != appliedHopIndex;
    if (! fftChanged && ! hopChanged)
        return;

    const int fftSize = fftSizeForIndex (index);   // 0 == "Auto"
    // The runtime settings are written from the audio thread every block, so
    // pass them in explicitly: the build below runs with no lock held and must not read any
    // field the audio thread owns.
    const int bankSize = 2 << juce::jlimit (0, static_cast<int> (bankSizeChoices.size()) - 1,
                                            static_cast<int> (bankSizeParam->load() + 0.5f));
    const float residual = residualParam->load() * 0.01f;
    const int seed = static_cast<int> (seedParam->load() + 0.5f);
    engine.buildFftChange (fftSize, bankSize, residual, seed,
                           hopDivisorForIndex (hopIndex));   // message thread, no audio lock
    int64_t writeHead = 0;
    {
        juce::ScopedLock lock (engineLock);
        engine.commitFftChange();                  // brief critical section: the only pause
        writeHead = engine.getWriteCount();        // still under the lock: the commit keeps it
    }
    appliedFftIndex = index;
    appliedHopIndex = hopIndex;
    setLatencySamples (engine.getLatencySamples());

    // The re-prepare keeps the input history, so the waveform cannot detect it
    // from used < capacity. Publish a one-second input-time warm hold past the
    // current write head; the waveform shows its WARMING UP toast while the
    // engine writes into that window, then clears. UI-only metadata.
    const int64_t holdSamples = (int64_t) std::llround (preparedSampleRate * kWarmHoldSeconds);
    uiWarmUntilWrite.store (writeHead + holdSamples, std::memory_order_release);
    uiResetEpoch.fetch_add (1, std::memory_order_release);
    uiDataRevision.fetch_add (1, std::memory_order_release);
}

bool SpectralStretchAudioProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto& out = layouts.getMainOutputChannelSet();
    if (out != juce::AudioChannelSet::mono() && out != juce::AudioChannelSet::stereo())
        return false;

    // The engine analyses each channel separately, so input and output layouts must match.
    return layouts.getMainInputChannelSet() == out;
}

//==============================================================================
void SpectralStretchAudioProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;

    const int numSamples = buffer.getNumSamples();
    const int numCh = juce::jmin (preparedChannels, buffer.getNumChannels());
    if (numCh <= 0 || numSamples <= 0)
        return;

    const bool isEnabled = enabledParam->load() > 0.5f;

    // Reset Playhead is a momentary trigger, not a continuous setting: only a 0.5
    // crossing in either direction seeks; holding it at 1 does not retrigger. The
    // seek is applied under the engine lock in the render loop, after the current
    // input sample is written, so it lands at the latest legal input.
    const bool resetPlayheadNow = resetPlayheadParam->load() > 0.5f;
    bool resetPlayheadEdge = resetPlayheadNow != resetPlayheadLast;
    resetPlayheadLast = resetPlayheadNow;

    speedSmoothed.setTargetValue (speedParam->load() * 0.01f);
    pitchSmoothed.setTargetValue (pitchParam->load());
    formantSmoothed.setTargetValue (formantParam->load());
    cloneAmountSmoothed.setTargetValue (cloneAmountParam->load() * 0.01f);
    cloneShiftSmoothed.setTargetValue (cloneShiftParam->load());
    cloneSpreadSmoothed.setTargetValue (cloneSpreadParam->load() * 0.01f);
    refractorSmoothed.setTargetValue (refractorParam->load() * 0.01f);
    mixSmoothed.setTargetValue (mixParam->load() * 0.01f);
    enableSmoothed.setTargetValue (isEnabled ? 1.0f : 0.0f);
    gainSmoothed.setTargetValue (juce::Decibels::decibelsToGain (gainParam->load()));
    releaseSmoothed.setTargetValue (releaseParam->load());
    pluckAmountSmoothed.setTargetValue (pluckAmountParam->load() * 0.01f);
    cutoffSmoothed.setTargetValue (cutoffParam->load());
    balanceSmoothed.setTargetValue (balanceParam->load());
    combSweepSmoothed.setTargetValue (combSweepParam->load() * 0.01f);
    combRateSmoothed.setTargetValue (combRateParam->load());
    blurAmountSmoothed.setTargetValue (blurAmountParam->load() * 0.01f);
    blurTensionSmoothed.setTargetValue (blurTensionParam->load());
    spectralTiltSmoothed.setTargetValue (spectralTiltParam->load());
    phaseDecorrelationSmoothed.setTargetValue (phaseDecorrelationParam->load() * 0.01f);
    sineLimiterThresholdSmoothed.setTargetValue (juce::Decibels::decibelsToGain (sineLimiterThresholdParam->load()));

    // ---- host tempo ---------------------------------------------------------
    // The Hold division is relative to the host tempo. Read it every block; 120 BPM
    // when the host reports no position or no valid tempo. This is independent of the
    // transport follow below: the tempo is a project property, not a transport state.
    float blockBpm = 120.0f;
    if (auto* hostHead = getPlayHead())
        if (const auto info = hostHead->getPosition())
            if (const auto bpm = info->getBpm(); bpm.hasValue() && *bpm > 0.0)
                blockBpm = static_cast<float> (*bpm);

    // ---- host transport follow ---------------------------------
    // freeRunning == true, a null playhead, or position info without a valid
    // time mean "free-run": exactly today's behaviour (no snap, no fade). A
    // start (isPlaying false -> true) re-syncs the engine to the latest input; a locate or
    // a host loop (a host-time jump beyond the block advance) does the same reset but as a
    // SEEK epoch, so the spectrograph keeps its trace and re-anchors at the new position.
    // pause/stop fades only the wet path (the latency-aligned dry path is untouched).
    bool hostTransport = false;
    bool hostPlaying = false;
    bool snapToLatest = false;
    bool seekToLatest = false;
    bool hostSamplesValid = false;
    bool hostPpqValid = false;
    int64_t hostSamples = 0;
    double hostPpq = 0.0;

    if (freeRunningParam->load() <= 0.5f)
    {
        if (auto* hostHead = getPlayHead())
        {
            if (const auto info = hostHead->getPosition())
            {
                hostTransport = true;
                hostPlaying = info->getIsPlaying();

                const auto ppq = info->getPpqPosition();
                const auto bpm = info->getBpm();
                hostPpqValid = ppq.hasValue();
                if (hostPpqValid)
                    hostPpq = *ppq;

                auto samples = info->getTimeInSamples();
                if (! samples.hasValue())
                {
                    // Fall back to musical time (some hosts omit sample time).
                    if (ppq.hasValue() && bpm.hasValue() && *bpm > 0.0)
                        samples = (int64_t) std::llround (*ppq * 60.0 / *bpm * getSampleRate());
                }
                hostSamplesValid = samples.hasValue();
                if (hostSamplesValid)
                    hostSamples = *samples;

                if (hostPlaying)
                {
                    transportHasPlayed = true;
                    if (! transportWasPlaying)
                    {
                        snapToLatest = true;                        // start
                    }
                    else if (hostSamplesValid && transportHasPosition)
                    {
                        const int64_t drift = hostSamples
                                            - (transportLastSamples + (int64_t) numSamples);
                        // openDAW fragments an automated block at its parameter-update grid; the
                        // sub-block transport position can sit a little off the contiguous block clock.
                        // Treat a hop below 50 ms as clock jitter, not a locate: a real locate/loop is
                        // far larger, and resetting the synth every fragment would pin the playhead.
                        const int64_t driftTolerance = juce::jmax<int64_t> (
                            (int64_t) numSamples,
                            (int64_t) std::llround (preparedSampleRate * 0.05));
                        if (drift > driftTolerance || drift < -driftTolerance)
                        {
                            snapToLatest = true;                    // locate
                            seekToLatest = true;                    // ... keep the trace
                        }
                    }
                }

                if (hostSamplesValid)
                {
                    transportLastSamples = hostSamples;
                    transportHasPosition = true;
                }
                else
                {
                    transportHasPosition = false;
                }
                transportWasPlaying = hostPlaying;
            }
        }
    }

    if (! hostTransport)
    {
        transportWasPlaying = false;
        transportHasPlayed = false;
        transportHasPosition = false;
    }

    // Host time mapping for the hold grid and the display. A transport that has never
    // played is free-run (there is no host time to follow yet).
    const bool followHost = hostTransport && transportHasPlayed
                            && (hostSamplesValid || hostPpqValid);
    transportFollowing.store (followHost, std::memory_order_relaxed);

    if (snapToLatest)
        synthRunning = false;   // the first synth sample re-syncs readPos + clears state

    // A start/locate restarts the wet fade from 0; pause/stop ramps it to 0. A
    // transport that has never reported playing (a host with no transport, or
    // a stopped default context such as the VST3 wrapper's) keeps free-running:
    // there is no wet signal that a "pause" could be silencing.
    if (snapToLatest)
        wetGateSmoothed.setCurrentAndTargetValue (0.0f);
    wetGateSmoothed.setTargetValue (hostTransport && transportHasPlayed && ! hostPlaying
                                        ? 0.0f : 1.0f);

    // The engine is shared with the message thread (mid-playback FFT-size changes), so the
    // whole render block runs under the engine lock; it is released at function exit.
    juce::ScopedLock lock (engineLock);

    engine.setSeed (static_cast<int> (seedParam->load() + 0.5f));
    engine.setBankSize (2 << juce::jlimit (0, static_cast<int> (bankSizeChoices.size()) - 1,
                                           static_cast<int> (bankSizeParam->load() + 0.5f)));
    engine.setResidual (residualParam->load() * 0.01f);

    // The visible combo is the per-partial Interpolation; the analysis-frame
    // resampling is an internal detail and is always cubic (the engine API keeps Interp for
    // the offline tests).
    const int glideIndex = juce::jlimit (0, 2, static_cast<int> (interpolationModeParam->load() + 0.5f));
    const ss::PitchGlide glide = static_cast<ss::PitchGlide> (glideIndex);
    const int combNotches = juce::jlimit (1, 16, static_cast<int> (combNotchesParam->load() + 0.5f));
    // Even-only width 2..8; the parameter exposes the four steps, this guard also keeps an
    // odd value restored from an older state on the nearest even step.
    int blurWidth = juce::jlimit (2, 8, static_cast<int> (blurWidthParam->load() + 0.5f));
    if ((blurWidth & 1) != 0) blurWidth = juce::jmin (blurWidth + 1, 8);
    // Discrete hold division: 0 = Off, 1..12 = 1/2048 .. 1/1.
    const int holdIndex = juce::jlimit (0, ss::kHoldDivisions,
                                        static_cast<int> (std::lround (timeQuantParam->load())));

    // Host time of the block's first output sample (and its PPQ), used to reference the
    // hold clock and to stamp the UI tap. Derived from PPQ only when the host omits sample
    // time, so both paths describe the same timeline.
    double blockHostSample = 0.0;
    if (followHost)
    {
        if (hostSamplesValid)
            blockHostSample = static_cast<double> (hostSamples);
        else
            blockHostSample = hostPpq * 60.0
                            / static_cast<double> (blockBpm > 0.0f ? blockBpm : 120.0f)
                            * preparedSampleRate;
    }
    const double hostBeatsPerSample = static_cast<double> (blockBpm > 0.0f ? blockBpm : 120.0f)
                                    / (60.0 * preparedSampleRate);

    float* data[2] = { buffer.getWritePointer (0), numCh > 1 ? buffer.getWritePointer (1) : nullptr };

    bool resetSeekApplied = false;

    for (int n = 0; n < numSamples; ++n)
    {
        float in[2] = { data[0][n], numCh > 1 ? data[1][n] : 0.0f };
        engine.writeFrame (in);

        // A Reset Playhead edge seeks after the current sample is written: the target is the
        // latest legal input, and the engine marks the jump as a seek epoch so the displays
        // keep their trace and re-anchor instead of treating it as a synth wipe.
        if (resetPlayheadEdge)
        {
            engine.seekToLatest();
            resetPlayheadEdge = false;
            resetSeekApplied = true;
        }

        // UI waveform A: the input sample just written, at its
        // absolute input position (mono mix; display only).
        uiHistory.pushInput (numCh > 1 ? 0.5f * (in[0] + in[1]) : in[0]);

        const float speed   = speedSmoothed.getNextValue();
        const float pitch   = pitchSmoothed.getNextValue();
        const float formant = formantSmoothed.getNextValue();
        const float cloneAmt = cloneAmountSmoothed.getNextValue();
        const float cloneSh  = cloneShiftSmoothed.getNextValue();
        const float cloneSpd = cloneSpreadSmoothed.getNextValue();
        const float refr    = refractorSmoothed.getNextValue();
        const float mix     = mixSmoothed.getNextValue();
        const float enableG = enableSmoothed.getNextValue();
        const float gain    = gainSmoothed.getNextValue();
        const float wetGate = wetGateSmoothed.getNextValue();

        const bool mixSilent = mixSmoothed.getTargetValue() <= 0.0f && mix <= 1.0e-5f;
        const bool synthOn = (isEnabled || enableG > 0.0f) && ! mixSilent;

        float wet[2] = { 0.0f, 0.0f };

        if (synthOn)
        {
            if (! synthRunning)
            {
                // The Reset Playhead seek above already reset the synth state at the latest
                // input; a second reset here would replace its seek epoch with a plain one.
                if (! resetSeekApplied)
                {
                    if (seekToLatest)
                        engine.seekToLatest();   // same reset, as a seek epoch for the display
                    else
                        engine.resetSynth();     // must run after writeFrame() of the current sample
                }
                synthRunning = true;
            }
            ss::Params p;
            p.speed = speed;
            p.pitchSemis = pitch;
            p.formantSemis = formant;
            p.cloneAmount = cloneAmt;
            p.cloneShift = cloneSh;
            p.cloneSpread = cloneSpd;
            p.refractor = refr;
            p.release = releaseSmoothed.getNextValue();
            p.pluckAmount = pluckAmountSmoothed.getNextValue();
            p.pluckCurve = juce::jlimit (0, 1, static_cast<int> (pluckCurveParam->load() + 0.5f));
            p.cutoff = cutoffSmoothed.getNextValue();
            p.balance = balanceSmoothed.getNextValue();
            p.combSweep = combSweepSmoothed.getNextValue();
            p.combNotches = combNotches;
            p.combRate = combRateSmoothed.getNextValue();
            p.blurAmount = blurAmountSmoothed.getNextValue();
            p.blurWidth = blurWidth;
            p.blurTension = blurTensionSmoothed.getNextValue();
            p.spectralTilt = spectralTiltSmoothed.getNextValue();
            p.phaseDecorrelation = phaseDecorrelationSmoothed.getNextValue();
            p.sineLimiterThreshold = sineLimiterThresholdSmoothed.getNextValue();
            p.interpolation = ss::Interp::cubic;   // internal analysis resampling
            p.pitchGlide = glide;
            p.pitchQuant = juce::jlimit (0.0f, 100.0f, pitchQuantParam->load());   // 0..100 % dial
            p.timeQuant = holdIndex;   // 0 = Off, 1..12 = 1/2048 .. 1/1
            p.bpm = blockBpm;
            p.transportFollow = followHost;
            if (followHost)
            {
                p.transportSample = blockHostSample + static_cast<double> (n);
                p.transportPpqValid = hostPpqValid;
                p.transportPpq = hostPpq + static_cast<double> (n) * hostBeatsPerSample;
            }

            // The wet sample is tagged with the engine's ACTUAL analysis
            // position for THIS sample, read BEFORE renderSample(): renderSample()
            // advances the playhead at its end, and resetSynth() (also reached from
            // commitFftChange()) re-syncs it. The old UI-side `uiWetPos` mirror was
            // not re-synced by those resets, so after a mid-playback FFT change it
            // drifted by the latency change (B drew phase-offset from A) and after a
            // far-clamp reset by up to the whole 30 s horizon (the wet tags left the
            // display buffer and the waveform appeared to drop out).
            const int64_t wetTag = (int64_t) std::llround (engine.getReadPos())
                                 + wetTagOffset.load (std::memory_order_relaxed);
            engine.renderSample (p, wet);

            // UI waveform B: the wet component as heard, stored at
            // the input position the playhead reconstructs (so it overlays A
            // in the same input-time axis). UI only.
            const float wetMono = numCh > 1 ? 0.5f * (wet[0] + wet[1]) : wet[0];
            uiHistory.pushWet (softLimit (wetMono) * gain * (mix * enableG) * wetGate, wetTag);
        }
        else
        {
            synthRunning = false;
        }

        const float m = synthOn ? mix * enableG : 0.0f;

        for (int c = 0; c < numCh; ++c)
        {
            // Dry signal is delayed by the plugin latency so wet and dry stay time-aligned.
            // wetGate silences only the wet path on transport pause/stop
            // (exactly 1.0f when free-running, so the default render is bit-identical).
            const float dry = engine.delayedDry (c);
            const float wetSample = softLimit (wet[c]) * gain * m;
            data[c][n] = dry * (1.0f - m) + wetSample * wetGate;
        }
    }

    // One UI-cache invalidation per block. Relaxed/acquire-release
    // only: the displays use it as a "did anything change" flag, never for
    // synchronising the data itself (UiWaveHistory publishes its own fields).
    uiDataRevision.fetch_add (1, std::memory_order_release);
}

//==============================================================================
// Read-only status getters for the editor's HEADER readout.
// Message-thread only; each takes engineLock (the audio thread holds it
// during a render block) and reads engine state — no audio path, no writes.
int SpectralStretchAudioProcessor::getAppliedFFTSize() const
{
    juce::ScopedLock lock (engineLock);
    return engine.getFFTSize();
}

int SpectralStretchAudioProcessor::getEngineHop() const
{
    juce::ScopedLock lock (engineLock);
    return engine.getHopSize();
}

int SpectralStretchAudioProcessor::getEngineLatencySamples() const
{
    juce::ScopedLock lock (engineLock);
    return engine.getLatencySamples();
}

int SpectralStretchAudioProcessor::getBankSize() const
{
    // The configured partial count, same mapping as processBlock's setBankSize.
    const int index = juce::jlimit (0, static_cast<int> (bankSizeChoices.size()) - 1,
                                    static_cast<int> (bankSizeParam->load() + 0.5f));
    return 2 << index;
}

int SpectralStretchAudioProcessor::getInterpolationModeIndex() const
{
    // Read-only view of the choice parameter. Despite the
    // historical ID it is the Interpolation index (0 Hold, 1 Linear, 2 Cubic);
    // the spectrograph no longer reads it. Never writes the parameter.
    if (interpolationModeParam == nullptr)
        return 0;
    return juce::jlimit (0, 2, static_cast<int> (interpolationModeParam->load() + 0.5f));
}

ss::SpectrumView SpectralStretchAudioProcessor::getEngineSpectrumView() const
{
    // The single lock-serialised UI read. Both engine
    // getters are const pure reads (EngineCore.cpp) — this only adds the
    // lock, never a write. The metadata-only playhead extension:
    // the waveform no longer copies the whole 30 s history every frame; its
    // decimated/high-resolution copies live in UiWaveHistory instead.
    juce::ScopedLock lock (engineLock);
    ss::SpectrumView v = engine.takeSpectrumView();
    engine.extendWithPlayhead (v, 0);
    return v;
}

bool SpectralStretchAudioProcessor::collectPartialFrames (std::vector<ss::PartialLineView>& out,
                                                           bool* isSeek)
{
#ifdef SPECTRALSTRETCH_UI
    webdisplay::drain (out, isSeek);
    return false;
#endif

    // Read-only hop-rate tap drain. The audio thread holds engineLock
    // for the whole render block, so this copy never races the ring writer.
    out.clear();
    if (isSeek != nullptr)
        *isSeek = false;
    juce::ScopedLock lock (engineLock);

    bool reset = false;
    const uint64_t epoch = engine.getPartialEpoch();
    if (epoch != partialEpochSeen)
    {
        partialEpochSeen = epoch;
        // A prepare resets the ring (write 0) so drain from the start; a seek
        // keeps the ring but must not replay pre-seek frames into the kept UI history.
        // The caller distinguishes the two through `isSeek`: a seek keeps the trace.
        // A seek cursor is the write index captured AT the seek, so frames published in the
        // same block as a host locate are still delivered (the first post-seek frame).
        const bool seek = engine.getPartialEpochIsSeek();
        partialFrameCursor = seek ? engine.getPartialFrameSeekCursor() : 0;
        if (isSeek != nullptr)
            *isSeek = seek;
        reset = true;
    }
    engine.drainPartialFrames (partialFrameCursor, out);
    return reset;
}

ss::WaveSnapshot SpectralStretchAudioProcessor::getWaveformSnapshot() const
{
#ifdef SPECTRALSTRETCH_UI
    return webdisplay::waveform();
#endif

    // UI-only waveform data: the lock-free decimated/hi-res history
    // copy, then the cheap playhead metadata from the engine (no history
    // copy). The engine lock is held only for takeSpectrumView /
    // extendWithPlayhead, both const pure reads.
    ss::WaveSnapshot snap;
    uiHistory.getSnapshot (snap);
    // UI-only reset/warm metadata (message-thread atomics; no audio state).
    snap.resetEpoch = uiResetEpoch.load (std::memory_order_acquire);
    snap.warmUntilWrite = uiWarmUntilWrite.load (std::memory_order_acquire);

    juce::ScopedLock lock (engineLock);
    ss::SpectrumView meta;   // metadata only: no partial/noise copy needed
    engine.extendWithPlayhead (meta, 0);
    // extendWithPlayhead() fills the playhead/horizon fields (not sampleRate /
    // latency); the sample rate comes from the prepared UI history.
    snap.writeCount = meta.writeCount;
    snap.readPos = meta.readPos;
    snap.effSpeed = meta.effSpeed;
    snap.lagMax = meta.lagMax;

    // The Follow window draws A from the engine's REAL 30 s
    // history around the playhead, not from the newest-only hi-res ring: with
    // the playhead mid-history (slow speed, locate, a full buffer) the ring
    // has no sample at readPos and A vanished. engine.copyHistoryAt is a const
    // pure read (copyRange) — no DSP state is written, so the golden audio is
    // untouched. ~2048 floats at 20 Hz is negligible, and the engine lock is
    // already held here.
    const int64_t centre = (int64_t) std::llround (snap.readPos);
    snap.followStart = centre - (int64_t) (ss::kWaveformFollowCopySamples / 2);
    engine.copyHistoryAt (snap.followStart, ss::kWaveformFollowCopySamples, snap.followMono);
    return snap;
}

ss::PlaybackInfo SpectralStretchAudioProcessor::getPlaybackInfo() const
{
#ifdef SPECTRALSTRETCH_UI
    return webdisplay::playback();
#endif

    // 60 Hz metadata only: the engine lock covers the block, but this is a
    // pure read of the playhead fields (no arrays), so it is cheap enough for every
    // display tick.
    juce::ScopedLock lock (engineLock);
    ss::SpectrumView meta;
    engine.extendWithPlayhead (meta, 0);
    return ss::PlaybackInfo { meta.readPos, meta.writeCount, meta.effSpeed };
}

ss::FollowWindowInfo SpectralStretchAudioProcessor::getFollowWindow (std::vector<float>& monoOut,
                                                                    std::vector<float>* wetOut) const
{
#ifdef SPECTRALSTRETCH_UI
    return webdisplay::follow (monoOut, wetOut);
#endif

    // The 60 Hz live Follow read. readPos, the live span and the history
    // copy all come from ONE lock, so the copy is centred on exactly the playhead the
    // UI draws (the old 20 Hz snapshot copy was up to 50 ms behind, which both
    // misaligned the trace and let it leave the copy after one frame).
    ss::FollowWindowInfo fw;
    int copy = 0;
    int64_t copyStart = 0;
    {
        juce::ScopedLock lock (engineLock);
        ss::SpectrumView meta;
        engine.extendWithPlayhead (meta, 0);

        fw.readPos = meta.readPos;
        fw.writeCount = meta.writeCount;
        fw.effSpeed = meta.effSpeed;
        fw.samples = ss::waveformFollowWindowSamples (preparedSampleRate, meta.effSpeed);

        copy = ss::waveformFollowCopySamples (fw.samples);
        const int64_t centre = (int64_t) std::llround (meta.readPos);
        fw.start = centre - (int64_t) (copy / 2);
        copyStart = fw.start;
        engine.copyHistoryAt (fw.start, copy, monoOut);   // const pure read, zero-fills edges
    }

    // The wet ring is plain atomics, so this lock-free live copy runs after
    // the engine lock is released and never delays the audio thread. It is centred on
    // the SAME readPos, so B moves with A at 60 Hz instead of blinking with the 20 Hz
    // snapshot. Positions ahead of the playhead are NaN (the wet does not exist there
    // yet) and the display leaves B out of them.
    if (wetOut != nullptr)
        uiHistory.copyWetRange (copyStart, copy, *wetOut);
    return fw;
}

bool SpectralStretchAudioProcessor::isFreeRunning() const noexcept
{
    return freeRunningParam != nullptr && freeRunningParam->load() > 0.5f;
}

bool SpectralStretchAudioProcessor::requestSeekToSample (int64_t sample)
{
    // FREE RUN only. The engine lock excludes the audio thread for the reset;
    // the wet gate starts at 0 and the normal free-run target ramps it back over
    // kTransportFadeSeconds, so the locate does not click.
    if (! isFreeRunning())
        return false;

    juce::ScopedLock lock (engineLock);
    engine.seekToSample (sample);
    wetGateSmoothed.setCurrentAndTargetValue (0.0f);
    return true;
}

//==============================================================================
juce::AudioProcessorEditor* SpectralStretchAudioProcessor::createEditor()
{
#ifndef SPECTRALSTRETCH_HEADLESS
    return new SpectralStretchEditor (*this);
#else
    return nullptr;   // the DSP module: the editor runs in ui.wasm
#endif
}

namespace
{
    // Serialised state version. 1 is the current three-item Interpolation list. A state with
    // no marker (or with a marker we do not recognise) predates that list and still carries
    // the old four-item index, so it is remapped on load.
    constexpr int kStateVersion = 1;

    void remapLegacyPitchGlide (juce::XmlElement& state)
    {
        if (state.getIntAttribute ("stateVersion", 0) == kStateVersion)
            return;
        if (auto* param = state.getChildByAttribute ("id", "interpolationMode"))
        {
            // Old list: 0 Step, 1 Hold, 2 Glide, 3 Smooth.
            // New list: 0 Hold, 1 Linear, 2 Cubic.
            // Both old flat modes become Hold, so a saved staircase never silently turns
            // into Linear or Cubic.
            const int oldIndex = juce::jlimit (0, 3, static_cast<int> (
                std::lround (param->getDoubleAttribute ("value", 0.0))));
            static constexpr int remap[4] = { 0, 0, 1, 2 };
            param->setAttribute ("value", remap[oldIndex]);
        }
    }
}

void SpectralStretchAudioProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    if (auto xml = apvts.copyState().createXml())
    {
        xml->setAttribute ("stateVersion", kStateVersion);
        copyXmlToBinary (*xml, destData);
    }
}

void SpectralStretchAudioProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    if (auto xml = getXmlFromBinary (data, sizeInBytes))
        if (xml->hasTagName (apvts.state.getType()))
        {
            remapLegacyPitchGlide (*xml);
            xml->removeAttribute ("stateVersion");   // envelope only, not APVTS state
            apvts.replaceState (juce::ValueTree::fromXml (*xml));
        }
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new SpectralStretchAudioProcessor();
}
