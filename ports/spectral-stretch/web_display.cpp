#include "web_display.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

#include "webclap_frames.h"

namespace webdisplay
{
namespace
{
    std::vector<ss::PartialLineView> pending;
    bool pendingSeek = false;
    ss::WaveSnapshot wave;
    std::vector<float> followWet;
    bool followingHost = false;
}

void applyWaveform (const std::uint8_t* payload, std::size_t size)
{
    // header, then the decimated envelope (min/max), then the absolute bucket starts, then the live follow window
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

    // the live follow copy: the input history around the playhead and the wet generated there. Both are
    // refreshed with the same lock as readPos, so a 60 Hz display tick can follow the playhead between the
    // (slower) decimated snapshots instead of holding the last frame.
    if (size < std::size_t (cursor - payload) + 10)
        return;
    std::uint16_t followCount = 0;
    std::int64_t followStart = 0;
    std::memcpy (&followCount, cursor, 2);
    std::memcpy (&followStart, cursor + 2, 8);
    cursor += 10;
    if (size < std::size_t (cursor - payload) + std::size_t (followCount) * 8)
        return;

    wave.followStart = followStart;
    wave.followMono.resize (followCount);
    followWet.resize (followCount);
    for (unsigned index = 0; index < followCount; ++index, cursor += 4)
        std::memcpy (&wave.followMono[index], cursor, 4);
    for (unsigned index = 0; index < followCount; ++index, cursor += 4)
        std::memcpy (&followWet[index], cursor, 4);

    // the last byte says whether the DSP tap is stamped in host time (FREE RUN off)
    if (size > std::size_t (cursor - payload))
        followingHost = *cursor != 0;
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

ss::PlaybackInfo playback()
{
    // The stand-in engine has no playhead: the DSP module's frame supplies the real metadata.
    return ss::PlaybackInfo { wave.readPos, wave.writeCount, wave.effSpeed };
}

bool transportFollowing() { return followingHost; }

ss::FollowWindowInfo follow (std::vector<float>& monoOut, std::vector<float>* wetOut)
{
    ss::FollowWindowInfo fw;
    fw.readPos = wave.readPos;
    fw.writeCount = wave.writeCount;
    fw.effSpeed = wave.effSpeed;
    fw.samples = ss::waveformFollowWindowSamples (wave.sampleRate, wave.effSpeed);
    const int copy = ss::waveformFollowCopySamples (fw.samples);
    const std::int64_t centre = (std::int64_t) std::llround (wave.readPos);
    fw.start = centre - (std::int64_t) (copy / 2);

    const auto copyRange = [&] (const std::vector<float>& source, std::vector<float>& target, float missing)
    {
        target.assign (std::size_t (copy), missing);
        if (source.empty())
            return;
        const std::int64_t first = std::max<std::int64_t> (0, wave.followStart - fw.start);
        const std::int64_t last = std::min<std::int64_t> (copy, wave.followStart + (std::int64_t) source.size() - fw.start);
        for (std::int64_t index = first; index < last; ++index)
            target[std::size_t (index)] = source[std::size_t (fw.start + index - wave.followStart)];
    };

    copyRange (wave.followMono, monoOut, 0.0f);
    if (wetOut != nullptr)
        copyRange (followWet, *wetOut, std::numeric_limits<float>::quiet_NaN());
    return fw;
}

void drain (std::vector<ss::PartialLineView>& out, bool* isSeek)
{
    out.clear();
    out.swap (pending);
    if (isSeek != nullptr)
        *isSeek = pendingSeek;
    pendingSeek = false;
}
}
