// Pluto - J / K / L like an editing program: L plays, again 2x, 4x, 8x; J the same backwards; K stops; K held with
// J / L steps frame by frame. The speed only: who moves the picture is the player's business.
#pragma once
#include <algorithm>
#include <cmath>

namespace glimpse::media {

struct Shuttle {
    int rate = 0;                 // 0 = not shuttling; 1, 2, 4, 8 or the same negative
    // dir +1 (L) / -1 (J). `playing`: normal playback counts as the first L.
    int Press(int dir, bool playing) {
        int cur = rate ? rate : playing ? 1 : 0;
        rate = cur != 0 && (cur > 0) == (dir > 0) ? std::clamp(cur * 2, -8, 8) : dir;
        return rate;
    }
    bool Reverse() const { return rate < 0; }
    void Stop() { rate = 0; }

    // Clock of a movement the player does itself (backwards, or a sequence): where the picture should be now.
    double from = 0, t0 = 0;      // position at t0 (seconds or frames), t0 in ms
    void Start(double pos, double now) { from = pos; t0 = now; }
    double At(double now, double unitsPerSecond = 1) const { return from + rate * unitsPerSecond * (now - t0) / 1000.0; }
};

} // namespace glimpse::media
