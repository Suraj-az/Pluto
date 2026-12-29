// Frame storage excludes codec working space and other allocations in this viewer.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace glimpse::media::seq_policy {
constexpr uint64_t MiB = 1ull << 20;

inline uint64_t Budget(int configuredMB, bool isolated, bool exr, uint64_t available,
                       uint64_t commit, uint64_t used) {
    const auto request = configuredMB > 0 ? uint64_t(configuredMB) * MiB : 2048 * MiB;
    // Leave room for simultaneous block decompression, display buffers and
    // outstanding frames of the previous pass. A setting is an upper bound.
    uint64_t bytes = std::min({request, available / 3, commit / 3});
    if (isolated) {
        const uint64_t limit = (exr ? 1280 : 1536) * MiB;
        bytes = std::min(bytes, used < limit ? limit - used : uint64_t(0));
    }
    return bytes;
}

inline int Buffer(double fps, double decode, int available, int stalls, bool resume) {
    // Sufficiently fast decoders need only a short runway. A slow decoder
    // benefits from extra frames after repeated underruns.
    const double seconds = decode >= fps * 1.2 ? .25 : decode <= 0 ? .75 : decode >= fps ? .6 : 1.5;
    const double extra = resume ? .25 * std::clamp(stalls, 0, 6) : 0.;
    const int frames = std::max(2, int(std::ceil(fps * (seconds + extra))));
    return std::clamp(frames, 1, std::max(1, available));
}
} // namespace glimpse::media::seq_policy
