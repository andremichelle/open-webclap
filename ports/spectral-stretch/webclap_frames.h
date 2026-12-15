// The frames the DSP module sends the editor's stand-in (juce::webclap::PageExtension), above the kit's own types.
//
//   partials  u8 seek, u16 count, then count lines of 25 bytes:
//             f64 content time, u64 key, f32 hz, f32 amp, u8 flags (bit 0 dying, bits 1..2 ghost)
//   waveform  u16 buckets, i32 bucketSize, i32 latency, f64 sampleRate/lagMax/readPos/effSpeed,
//             i64 writeCount/warmUntilWrite, u64 resetEpoch, then 4 x buckets f32 (inMin, inMax, wetMin, wetMax),
//             then 2 x buckets i64 (inStart, wetStart), then the live follow window:
//             u16 count, i64 start, count f32 input, count f32 wet (NaN where the wet does not exist yet),
//             u8 hostTime (the tap is stamped in host time, i.e. FREE RUN is off)
//   engine    u16 fft, u16 hop, u16 latency — sent once so the header's readout is real
#pragma once

#include <cstdint>

namespace spectralstretch_webclap
{
    constexpr std::uint8_t firstType = 64;   // juce::webclap::protocol::firstPluginType
    constexpr std::uint8_t partials = firstType;
    constexpr std::uint8_t waveform = firstType + 1;
    constexpr std::uint8_t engine = firstType + 2;

    constexpr int lineBytes = 25;
    constexpr int maxLines = 1024;
}
