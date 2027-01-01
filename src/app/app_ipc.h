// Pluto - broker <-> worker protocol. Owned by core.
//
//   Pluto.exe            broker: keyboard hook + selection (shell), tray, Settings / Guide windows, supervisor.
//                        No Direct2D / D3D / WIC / previewers - stays small and can't be taken down by a decoder.
//   Pluto.exe --worker <broker hwnd> [--test]
//                        the preview host (window, previewers, overlays; editors are started from it as before).
//
// Both sides talk with WM_COPYDATA to a window of the other: the broker's "PlutoMsgWindow" (hidden top-level, the
// tray's owner) and the worker's message-only "PlutoWorkerMsg" window (its HWND arrives in kHello). Receivers copy
// the payload and post it to themselves, so a sender is never blocked by the work. Worker -> broker heartbeats are
// plain posted messages every 2 s; the broker kills and restarts a worker that misses them for 6 s, that exits, or
// whose window doesn't answer a SendMessageTimeout, and then re-sends the last Show if the user was previewing.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include "core/preview_bench.h"
#include <cstring>
#include <string>
#include <vector>

namespace glimpse::ipc {

// broker -> worker (COPYDATASTRUCT::dwData)
constexpr ULONG_PTR kShow = 0x504C5410;       // ShowMsg
constexpr ULONG_PTR kHide = 0x504C5411;       // -
constexpr ULONG_PTR kSettings = 0x504C5412;   // settings changed: reload pluto.ini
constexpr ULONG_PTR kQuit = 0x504C5413;       // exit (idle policy, broker exit)
constexpr ULONG_PTR kSaved = 0x504C5414;      // a Quick Edit process saved <path>: reload if it is showing
constexpr ULONG_PTR kRaise = 0x504C5415;      // on_top=0 and the preview is covered: bring it to the front
constexpr ULONG_PTR kConfetti = 0x504C5416;   // uint64_t window: burst on that window's monitor (the GPU objects stay out of the broker)
constexpr ULONG_PTR kTestHang = 0x504C541F;   // --broker-test only: block the worker's UI thread for <ms>
// worker -> broker
constexpr ULONG_PTR kHello = 0x504C5420;      // HelloMsg: ready for Show
constexpr ULONG_PTR kVisibility = 0x504C5421; // VisMsg
constexpr ULONG_PTR kNavigate = 0x504C5422;   // NavMsg: the user moved to another item -> select it in Explorer
constexpr ULONG_PTR kOpenSettings = 0x504C5423;
constexpr ULONG_PTR kReady = 0x504C5424;      // NavMsg (explorer = 0, value = ready ms * 1000): current previewer ready
constexpr ULONG_PTR kSettingsWritten = 0x504C5425;   // the preview wrote pluto.ini (Keep on top...): reload, refresh Settings

constexpr ULONG_PTR kNotice = 0x504C5426;     // "title\0text": a tray notice for work that ended after the preview closed

// worker -> broker, posted: wParam = worker pid, lParam = 1 while files are being prepared for the clipboard
constexpr UINT WM_PLUTO_HEARTBEAT = WM_APP + 70;

constexpr ULONG_PTR kFirstDraw = 0x504C5428;
// Benchmark only. Generation, registered provider ID and whether the canvas clock applies.
constexpr ULONG_PTR kBenchProvider = 0x504C5429;
constexpr ULONG_PTR kBenchHidden = 0x504C542A;
constexpr DWORD kHeartbeatMs = 2000, kHeartbeatTimeoutMs = 6000;

// Sent only with the existing benchmark hide acknowledgement. No extra
// messaging between selection and first draw.
struct BenchHidden {
    PaintTiming timing;
    uint32_t generation;
    uint32_t reserved = 0;
};

#pragma pack(push, 4)
struct ShowHeader {
    uint32_t count, index, flags;   // flags: kFlagGrid, kFlagUpdate
    uint64_t explorer;
    uint32_t generation;
};
struct HelloMsg {
    uint64_t workerMsg, preview;
    uint32_t pid;
};
struct VisMsg {
    uint32_t visible;
    uint64_t preview, explorer;
    uint32_t generation;
};
struct NavHeader {
    uint64_t explorer;
    int64_t value;
    uint32_t generation;
};
#pragma pack(pop)
constexpr uint32_t kFlagGrid = 1, kFlagUpdate = 2, kFlagAction = 4, kFlagPassive = 8;   // kFlagAction: one more string after the items (ShowMsg::action)

struct ShowMsg {
    std::vector<std::wstring> items;
    int index = 0;
    HWND explorer = nullptr;
    bool grid = false, update = false;   // update: replace the navigation list only (complete selection arrived)
    bool passive = false;  // selection-follow and worker recovery must not request focus
    DWORD triggerTick = 0; // broker-side clock from the keyboard hook
    uint32_t generation = 0;
    std::wstring action;                 // run once the preview is up ("info", "model.full_scene" ...; PreviewHost::RunWhenReady)
};

inline std::vector<uint8_t> EncodeShow(const ShowMsg& m) {
    ShowHeader h{uint32_t(m.items.size()), uint32_t(m.index), (m.passive ? kFlagPassive : 0u) | (m.grid ? kFlagGrid : 0u) | (m.update ? kFlagUpdate : 0u) | (m.action.empty() ? 0u : kFlagAction),
                 uint64_t(uintptr_t(m.explorer)), m.generation};
    std::vector<uint8_t> out(sizeof h);
    memcpy(out.data(), &h, sizeof h);
    for (auto& s : m.items) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(s.c_str());
        out.insert(out.end(), p, p + (s.size() + 1) * sizeof(wchar_t));
    }
    if (!m.action.empty()) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(m.action.c_str());
        out.insert(out.end(), p, p + (m.action.size() + 1) * sizeof(wchar_t));
    }
    return out;
}

inline bool DecodeShow(const void* data, size_t bytes, ShowMsg& m) {
    if (!data || bytes < sizeof(ShowHeader)) return false;
    ShowHeader h;
    memcpy(&h, data, sizeof h);
    const wchar_t* p = reinterpret_cast<const wchar_t*>(static_cast<const uint8_t*>(data) + sizeof h);
    size_t n = (bytes - sizeof h) / sizeof(wchar_t);
    m = ShowMsg{};
    m.generation = h.generation;
    size_t i = 0;
    while (i < n && m.items.size() < h.count) {
        size_t start = i;
        while (i < n && p[i]) ++i;
        m.items.emplace_back(p + start, i - start);
        ++i;
    }
    if (m.items.size() != h.count || m.items.empty()) return false;
    if ((h.flags & kFlagAction) && i < n) {
        size_t start = i;
        while (i < n && p[i]) ++i;
        m.action.assign(p + start, i - start);
    }
    m.index = int(h.index < h.count ? h.index : 0);
    m.explorer = reinterpret_cast<HWND>(uintptr_t(h.explorer));
    m.passive = (h.flags & kFlagPassive) != 0;
    m.grid = (h.flags & kFlagGrid) != 0;
    m.update = (h.flags & kFlagUpdate) != 0;
    return true;
}

inline std::vector<uint8_t> EncodeNav(HWND explorer, int64_t value, const std::wstring& path, uint32_t generation) {
    NavHeader h{uint64_t(uintptr_t(explorer)), value, generation};
    std::vector<uint8_t> out(sizeof h);
    memcpy(out.data(), &h, sizeof h);
    const uint8_t* p = reinterpret_cast<const uint8_t*>(path.c_str());
    out.insert(out.end(), p, p + (path.size() + 1) * sizeof(wchar_t));
    return out;
}

inline bool DecodeNav(const void* data, size_t bytes, HWND& explorer, int64_t& value, std::wstring& path, uint32_t& generation) {
    if (!data || bytes < sizeof(NavHeader)) return false;
    NavHeader h;
    memcpy(&h, data, sizeof h);
    explorer = reinterpret_cast<HWND>(uintptr_t(h.explorer));
    value = h.value;
    generation = h.generation;
    const wchar_t* p = reinterpret_cast<const wchar_t*>(static_cast<const uint8_t*>(data) + sizeof h);
    size_t n = (bytes - sizeof h) / sizeof(wchar_t);
    path.assign(p, n);
    while (!path.empty() && path.back() == 0) path.pop_back();
    return true;
}

// Send one message; false when the other side is gone or doesn't answer within timeoutMs (hung).
inline bool Send(HWND to, ULONG_PTR kind, const void* data, size_t bytes, UINT timeoutMs = 1500) {
    if (!to || !IsWindow(to)) return false;
    COPYDATASTRUCT cd{kind, DWORD(bytes), const_cast<void*>(data)};
    DWORD_PTR r = 0;
    return SendMessageTimeoutW(to, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cd), SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT, timeoutMs, &r) && r;
}
inline bool Send(HWND to, ULONG_PTR kind, const std::vector<uint8_t>& b, UINT timeoutMs = 1500) {
    return Send(to, kind, b.data(), b.size(), timeoutMs);
}

} // namespace glimpse::ipc
