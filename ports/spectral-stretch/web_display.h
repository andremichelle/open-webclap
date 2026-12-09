// The editor's stand-in display data: what the DSP module sends (webclap_frames.h) and the patched processor getters
// serve to UiSpectrograph / UiWaveform. UI module only.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "SpectralEngine.h"
#include "UiHistory.h"

namespace webdisplay
{
    void apply (std::uint8_t type, const std::uint8_t* payload, std::size_t size);
    const ss::WaveSnapshot& waveform();
    ss::FollowWindowInfo follow (std::vector<float>& monoOut, std::vector<float>* wetOut);
    ss::PlaybackInfo playback();
    bool transportFollowing();
    void drain (std::vector<ss::PartialLineView>& out, bool* isSeek);
}
