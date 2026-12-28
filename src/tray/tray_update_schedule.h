// Pluto - deadlines for the single automatic update timer. Only the tray thread changes them.
#pragma once
#include <cstdint>

namespace glimpse::tray::update {

struct Schedule {
    static constexpr unsigned first = 3 * 60 * 1000, hourly = 60 * 60 * 1000, settle = 30000;
    uint64_t due = 0;
    bool retry = false;

    void Start(uint64_t now) { due = now + first; retry = false; }
    void Resume(uint64_t now) {
        // Never bring a future check forward. A WM_TIMER already in the queue can
        // survive resetting the timer, so check the deadline again on delivery.
        if (due && due < now + settle) due = now + settle;
    }
    void Retry(uint64_t now) { due = now + settle; retry = true; }
    unsigned Remaining(uint64_t now) const { return due > now ? unsigned(due - now) : 0; }
    bool Take(uint64_t now, bool& isRetry) {
        if (!due || now < due) return false;
        isRetry = retry;
        retry = false;
        due = now + hourly;
        return true;
    }
};

} // namespace glimpse::tray::update
