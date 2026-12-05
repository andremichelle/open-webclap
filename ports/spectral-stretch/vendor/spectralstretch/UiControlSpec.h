#pragma once

#include <juce_core/juce_core.h>

// UiControlSpec — display metadata for the editor's controls (,,
//).
//
// Header-only and deliberately independent of the engine: the four-hero
// fixed-zone hierarchy, the group-relative display names, the meaningful arc
// floor (`arcFrom`) and Seed's `noArc` are UI presentation only. Parameter
// IDs, ranges, defaults and behaviour live in PluginProcessor.cpp and are
// unchanged. The labels rely on the visible group header for context
// (BLUR shows Amount/Width/Tension, not Blur Amount/...), at every window size.
// reduces the hierarchy to three tiers (hero / large / small): the old
// medium controls were promoted to large, so there is no medium tier any more.
namespace UiControlSpec
{
    enum class Tier { hero, large, small };

    inline juce::String shortName (const juce::String& id)
    {
        // Group-relative display names: the visible group
        // header already carries the context, so the control does not repeat
        // it (BLUR shows Amount/Width/Tension, not Blur Amount/...). Tooltips
        // keep the full names. MOTION/ENGINE read naturally as-is.
        if (id == "speed")               return "Speed";
        if (id == "pitch")               return "Pitch";
        if (id == "formantSemis")        return "Formant";
        if (id == "refractor")           return "Refractor";
        if (id == "release")             return "Release";
        if (id == "pluckAmount")         return "Pluck";
        if (id == "pluckCurve")          return "Highs";
        if (id == "residual")            return "Residual";
        if (id == "phaseDecorrelation")  return "Phase Decorr";
        if (id == "cloneAmount")         return "Amount";
        if (id == "cloneShift")          return "Shift";
        if (id == "cloneSpread")         return "Spread";
        if (id == "combSweep")           return "Sweep";
        if (id == "combNotches")         return "Notches";
        if (id == "combRate")            return "Rate";
        if (id == "blurAmount")          return "Amount";
        if (id == "blurWidth")           return "Width";
        if (id == "blurTension")         return "Tension";
        if (id == "cutoff")              return "Cutoff";
        if (id == "balance")             return "Balance";
        if (id == "spectralTilt")        return "Tilt";
        if (id == "sineLimiterThreshold") return "Limiter";
        if (id == "bankSize")            return "Bank";
        if (id == "fftSize")             return "FFT";
        if (id == "hopSize")             return "Hop";
        if (id == "interpolationMode")   return "Interpolation";
        if (id == "pitchQuant")          return "Grid";
        if (id == "timeQuant")           return "Hold";
        if (id == "seed")                return "Seed";
        if (id == "enabled")             return "Enabled";
        if (id == "freeRunning")         return "FREE RUN";
        if (id == "mix")                 return "Mix";
        if (id == "gain")                return "Gain";
        return id;
    }

    // Kept for the editor's width fitting: the group-relative names are
    // already compact, so both forms are now the same.
    inline juce::String compactName (const juce::String& id)
    {
        return shortName (id);
    }
    inline Tier tierFor (const juce::String& id)
    {
        // Three tiers only: four heroes, then the large effects (the
        // former medium main controls now live here too), then the white
        // small/niche tier. The three frame dials (Sweep, Grid, Hold) sit in
        // the large tier because they define the effect; Pitch, Formant and
        // Spectral Tilt are fine trims and sit in the small tier.
        if (id == "speed" || id == "refractor" || id == "cutoff" || id == "blurAmount")
            return Tier::hero;

        if (id == "residual" || id == "release"
            || id == "phaseDecorrelation" || id == "balance"
            || id == "sineLimiterThreshold" || id == "mix" || id == "gain"
            || id == "cloneAmount" || id == "combSweep" || id == "pitchQuant"
            || id == "timeQuant")
            return Tier::large;

        return Tier::small;
    }

    inline const char* tierName (Tier tier)
    {
        return tier == Tier::hero ? "hero"
             : tier == Tier::large ? "large" : "small";
    }

    // The arc is drawn from this normalised position to the current value;
    // at the floor it is empty (never a full ring).
    inline float arcFrom (const juce::String& id)
    {
        if (id == "speed" || id == "pitch" || id == "formantSemis" || id == "cloneShift"
            || id == "gain" || id == "balance" || id == "spectralTilt" || id == "blurTension")
            return 0.5f;

        if (id == "sineLimiterThreshold")
            return 1.0f;   // 0 dB at the right; the arc fills leftwards

        return 0.0f;       // unipolar controls start at 0 / min
    }

    inline bool hasArc (const juce::String& id)
    {
        return id != "seed";   // Seed is a discrete choice, not a level
    }
}
