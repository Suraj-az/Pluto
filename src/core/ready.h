// Pluto - "Keep previews ready" (Settings > Performance): the one setting for what stays loaded while nothing is
// previewed - the preview process, its graphics device and the video engine inside it.
//   ready=auto     (default) everything stays loaded; it is given back only when Windows runs low on memory
//   ready=always   never given back
//   ready=save     given back after ready.minutes without a preview
#pragma once
#include "core/config.h"
#include <windows.h>
#include <algorithm>

namespace glimpse {

enum class Ready { Auto, Always, Save };

inline Ready ReadyMode() {
    std::wstring s = CfgStr(L"ready", L"");
    if (s == L"save") return Ready::Save;
    if (s == L"always") return Ready::Always;
    // Before 2.1 there were two settings; "keep the preview process loaded" meant always.
    if (s.empty() && CfgBool(L"worker.keep_loaded", false)) return Ready::Always;
    return Ready::Auto;
}
inline int ReadyMinutes() { return std::clamp(CfgInt(L"ready.minutes", CfgInt(L"worker.idle_minutes", 10)), 1, 24 * 60); }

// Physical memory left: tight = another program needs it more than an instant preview; roomy = plenty again (the gap
// between the two keeps Pluto from letting go and reloading in turns).
struct MemoryState { bool tight = false, roomy = true; };
inline int g_memoryTest = 0;   // broker test: 1 = tight, 2 = roomy
inline MemoryState MemoryNow() {
    if (g_memoryTest) return {g_memoryTest == 1, g_memoryTest == 2};
    MEMORYSTATUSEX m{sizeof m};
    if (!GlobalMemoryStatusEx(&m)) return {};
    constexpr DWORDLONG GB = 1ull << 30;
    MemoryState s;
    s.tight = m.ullAvailPhys < std::max<DWORDLONG>(GB, m.ullTotalPhys / 16) || m.ullAvailPageFile < 2 * GB;
    s.roomy = m.ullAvailPhys > std::max<DWORDLONG>(2 * GB, m.ullTotalPhys / 8) && m.ullAvailPageFile > 4 * GB;
    return s;
}
// Query only while there is pending background work. No idle polling.
inline bool OnConstrainedPower() {
    SYSTEM_POWER_STATUS power{};
    return GetSystemPowerStatus(&power) && (!power.ACLineStatus || power.SystemStatusFlag == 1);
}
inline bool KeepReady() {
    switch (ReadyMode()) {
    case Ready::Always: return true;
    case Ready::Save: return false;
    default: return !MemoryNow().tight;
    }
}

} // namespace glimpse
