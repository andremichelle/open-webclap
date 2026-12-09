/*
    Spectral Stretch as module.wasm: the desktop plugin's own processor, wrapped by juce_webclap_clap.cpp. The editor
    is left out of this module (SPECTRALSTRETCH_HEADLESS), as in the other JUCE ports; it runs in ui.wasm.

    The processor's engine is the desktop DSP, unchanged. What the editor shows beside parameters and state (the
    spectrograph's partials, the waveform, the engine readout) crosses as page frames (frames.h, PageExtension below).
*/
#include <juce_webclap/juce_webclap_clap.h>

#include <clap/plugin-features.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

#include "webclap_frames.h"
#include "PluginProcessor.h"


namespace
{
struct SpectralPage final : juce::webclap::PageExtension
{
    std::vector<ss::PartialLineView> frames;
    std::vector<std::uint8_t> bytes;
    bool sentEngine = false;

    void opened() override { sentEngine = false; }

    void update (juce::AudioProcessor& processor, const Sender& send) override
    {
        auto& p = static_cast<SpectralStretchAudioProcessor&> (processor);

        sendWaveform (p, send);

        if (! sentEngine)
        {
            sentEngine = true;
            std::uint8_t info[6];
            const auto put = [] (std::uint8_t* d, unsigned v)
            {
                d[0] = std::uint8_t (v & 0xffu);
                d[1] = std::uint8_t ((v >> 8) & 0xffu);
            };
            put (info + 0, unsigned (p.getAppliedFFTSize()));
            put (info + 2, unsigned (p.getEngineHop()));
            put (info + 4, unsigned (p.getEngineLatencySamples()));
            send (spectralstretch_webclap::engine, info, sizeof (info));
        }

        frames.clear();
        bool seek = false;
        p.collectPartialFrames (frames, &seek);
        if (frames.empty())
            return;

        // the newest hop's lines only: the editor redraws at 30 Hz, so the older hops in this drain add nothing
        const double newest = frames.back().time;
        std::size_t first = frames.size();
        while (first > 0 && frames[first - 1].time == newest)
            --first;
        std::size_t count = frames.size() - first;
        if (count > std::size_t (spectralstretch_webclap::maxLines))
        {
            first += count - std::size_t (spectralstretch_webclap::maxLines);
            count = std::size_t (spectralstretch_webclap::maxLines);
        }

        constexpr std::size_t lineBytes = std::size_t (spectralstretch_webclap::lineBytes);
        bytes.assign (3 + count * lineBytes, 0);
        bytes[0] = seek ? 1 : 0;
        bytes[1] = std::uint8_t (count & 0xffu);
        bytes[2] = std::uint8_t ((count >> 8) & 0xffu);
        std::uint8_t* cursor = bytes.data() + 3;
        for (std::size_t index = 0; index < count; ++index, cursor += lineBytes)
        {
            const auto& line = frames[first + index];
            std::memcpy (cursor + 0, &line.time, 8);
            std::memcpy (cursor + 8, &line.key, 8);
            std::memcpy (cursor + 16, &line.hz, 4);
            std::memcpy (cursor + 20, &line.amp, 4);
            cursor[24] = std::uint8_t ((line.dying ? 1u : 0u) | ((unsigned (line.ghost) & 3u) << 1));
        }
        send (spectralstretch_webclap::partials, bytes.data(), bytes.size());
    }

    static void sendWaveform (SpectralStretchAudioProcessor& p, const Sender& send)
    {
        const auto snap = p.getWaveformSnapshot();
        std::vector<float> followMono, followWet;
        const auto follow = p.getFollowWindow (followMono, &followWet);   // one lock: playhead + live history
        const int total = int (snap.inMin.size());
        if (total <= 0 || snap.inMax.size() != snap.inMin.size())
            return;

        const int buckets = std::min (512, total);
        const int step = std::max (1, total / buckets);

        std::vector<std::uint8_t> out;
        out.reserve (96 + std::size_t (buckets) * 16 + followMono.size() * 8);
        const auto put = [&out] (const void* data, std::size_t size)
        {
            const auto* bytes = static_cast<const std::uint8_t*> (data);
            out.insert (out.end(), bytes, bytes + size);
        };

        std::uint16_t bucketCount = std::uint16_t (buckets);
        std::int32_t bucketSize = std::int32_t (snap.bucketSize) * step, latency = std::int32_t (snap.latency);
        put (&bucketCount, 2);
        put (&bucketSize, 4);
        put (&latency, 4);
        put (&snap.sampleRate, 8);
        put (&snap.lagMax, 8);
        put (&follow.readPos, 8);
        put (&follow.effSpeed, 8);
        put (&follow.writeCount, 8);
        put (&snap.warmUntilWrite, 8);
        put (&snap.resetEpoch, 8);

        const bool hasWet = snap.wetMin.size() == snap.inMin.size() && snap.wetMax.size() == snap.inMin.size();
        const bool hasStarts = snap.inStart.size() == snap.inMin.size();
        for (int index = 0; index < buckets; ++index)
        {
            const int from = index * step;
            const int to = index == buckets - 1 ? total : std::min (total, from + step);
            float inMin = 0.0f, inMax = 0.0f, wetMin = 0.0f, wetMax = 0.0f;
            for (int sample = from; sample < to; ++sample)
            {
                inMin = std::min (inMin, snap.inMin[std::size_t (sample)]);
                inMax = std::max (inMax, snap.inMax[std::size_t (sample)]);
                if (hasWet)
                {
                    wetMin = std::min (wetMin, snap.wetMin[std::size_t (sample)]);
                    wetMax = std::max (wetMax, snap.wetMax[std::size_t (sample)]);
                }
            }
            put (&inMin, 4);
            put (&inMax, 4);
            put (&wetMin, 4);
            put (&wetMax, 4);
        }
        for (int index = 0; index < buckets; ++index)
        {
            const std::int64_t start = hasStarts ? snap.inStart[std::size_t (index * step)] / step : 0;
            put (&start, 8);
        }
        for (int index = 0; index < buckets; ++index)
        {
            const std::int64_t start = hasStarts && snap.wetStart.size() == snap.inMin.size()
                ? snap.wetStart[std::size_t (index * step)] / step : 0;
            put (&start, 8);
        }

        // The live follow window, used by the editor's 60 Hz waveform tick between decimated snapshots.
        const std::uint16_t followCount = std::uint16_t (std::min<std::size_t> (followMono.size(), 0xffffu));
        put (&followCount, 2);
        put (&follow.start, 8);
        for (std::size_t index = 0; index < followCount; ++index)
        {
            const float value = followMono[index];
            put (&value, 4);
        }
        const float missing = std::numeric_limits<float>::quiet_NaN();
        for (std::size_t index = 0; index < followCount; ++index)
        {
            const float value = index < followWet.size() ? followWet[index] : missing;
            put (&value, 4);
        }
        const std::uint8_t followingHost = p.isTransportFollowing() ? 1 : 0;
        put (&followingHost, 1);
        send (spectralstretch_webclap::waveform, out.data(), out.size());
    }
};
} // namespace

std::unique_ptr<juce::webclap::PageExtension> juce::webclap::createPageExtension()
{
    return std::make_unique<SpectralPage>();
}

namespace juce::webclap
{
const ClapPluginInfo& getClapPluginInfo()
{
    static const char* const features[] = { CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, "pitch",
                                            "opendaw:device-panel", "opendaw:device-panel-width:472", nullptr };

    static const ClapPluginInfo info {
        "studio.opendaw.commons.spectral-stretch",
        "Spectral Stretch",
        "Kanaris",
        "",
        "0.2.1",
        "Spectral time stretch, pitch shift and freeze: the input is tracked as a bank of sine partials and "
        "resynthesised at another speed, pitch or grid, with a spectrograph of what it hears.",
        features,
        "/ui/index.html",
        900, 520,
        true, "/ui/panel.html", 472, 176
    };
    return info;
}
} // namespace juce::webclap
