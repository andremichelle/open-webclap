#include "web_display.h"

#include <cstring>

#include "webclap_frames.h"

namespace webdisplay
{
namespace
{
    std::vector<ss::PartialLineView> pending;
    bool pendingSeek = false;
    ss::WaveSnapshot wave;
}

void applyWaveform (const std::uint8_t* payload, std::size_t size)
{
    constexpr std::size_t header = 2 + 4 + 4 + 8 * 4 + 8 * 2 + 8;
    if (size < header)
        return;
    std::uint16_t buckets = 0;
    std::int32_t bucketSize = 1, latency = 0;
    std::memcpy (&buckets, payload + 0, 2);
    std::memcpy (&bucketSize, payload + 2, 4);
    std::memcpy (&latency, payload + 6, 4);
    if (size < header + std::size_t (buckets) * 32)
        return;

    std::memcpy (&wave.sampleRate, payload + 10, 8);
    std::memcpy (&wave.lagMax, payload + 18, 8);
    std::memcpy (&wave.readPos, payload + 26, 8);
    std::memcpy (&wave.effSpeed, payload + 34, 8);
    std::memcpy (&wave.writeCount, payload + 42, 8);
    std::memcpy (&wave.warmUntilWrite, payload + 50, 8);
    std::memcpy (&wave.resetEpoch, payload + 58, 8);
    wave.bucketSize = bucketSize;
    wave.bucketCount = buckets;
    wave.latency = latency;
    wave.inMin.resize (buckets);
    wave.inMax.resize (buckets);
    wave.wetMin.resize (buckets);
    wave.wetMax.resize (buckets);
    wave.inStart.resize (buckets);
    wave.wetStart.resize (buckets);
    wave.hiIn.clear();
    wave.hiWet.clear();
    wave.hiInTag.clear();
    wave.hiWetTag.clear();
    wave.followMono.clear();
    const std::uint8_t* cursor = payload + header;
    for (unsigned index = 0; index < buckets; ++index, cursor += 16)
    {
        std::memcpy (&wave.inMin[index], cursor + 0, 4);
        std::memcpy (&wave.inMax[index], cursor + 4, 4);
        std::memcpy (&wave.wetMin[index], cursor + 8, 4);
        std::memcpy (&wave.wetMax[index], cursor + 12, 4);
    }
    for (unsigned index = 0; index < buckets; ++index, cursor += 8)
        std::memcpy (&wave.inStart[index], cursor, 8);
    for (unsigned index = 0; index < buckets; ++index, cursor += 8)
        std::memcpy (&wave.wetStart[index], cursor, 8);
}

void apply (std::uint8_t type, const std::uint8_t* payload, std::size_t size)
{
    if (type == spectralstretch_webclap::waveform)
    {
        applyWaveform (payload, size);
        return;
    }
    if (type != spectralstretch_webclap::partials || size < 3)
        return;

    const bool seek = payload[0] != 0;
    const unsigned count = unsigned (payload[1]) | (unsigned (payload[2]) << 8);
    if (size < 3 + count * spectralstretch_webclap::lineBytes)
        return;

    if (seek)
        pendingSeek = true;

    pending.reserve (pending.size() + count);
    const std::uint8_t* cursor = payload + 3;
    for (unsigned index = 0; index < count; ++index, cursor += spectralstretch_webclap::lineBytes)
    {
        ss::PartialLineView line;
        std::memcpy (&line.time, cursor + 0, 8);
        std::memcpy (&line.key, cursor + 8, 8);
        std::memcpy (&line.hz, cursor + 16, 4);
        std::memcpy (&line.amp, cursor + 20, 4);
        const std::uint8_t flags = cursor[24];
        line.dying = (flags & 1u) != 0;
        line.ghost = int ((flags >> 1) & 3u);
        pending.push_back (line);
    }
}

const ss::WaveSnapshot& waveform() { return wave; }

void drain (std::vector<ss::PartialLineView>& out, bool* isSeek)
{
    out.clear();
    out.swap (pending);
    if (isSeek != nullptr)
        *isSeek = pendingSeek;
    pendingSeek = false;
}
}
