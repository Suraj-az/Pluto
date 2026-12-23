// One-shot read-only preview. The file and lifetime are chosen by the broker.
// No paths, window handles or command lines are accepted from the renderer.
#pragma once
#include <windows.h>
#include <atomic>
#include <memory>
#include <string>

namespace glimpse::app::protected_view {
constexpr UINT kFinished = WM_APP + 238;
constexpr UINT kOpened = WM_APP + 240;
// Only the supervisor consumes these exit values. They never authorize a
// write or a process launch. The original path stays in the supervisor.
constexpr DWORD kPrevious = 0x504c0101, kNext = 0x504c0102, kEdit = 0x504c0103, kSequence = 0x504c0104, 
                kOpen = 0x504c0105, kOpenWith = 0x504c0106, kReveal = 0x504c0107;
struct Request {
    std::atomic<bool> cancelled{};
    bool verifiedEdit{};  // Written by the supervisor before publishing result.
    DWORD generation{};
    HWND receiver{};
    bool passive{}, test{}, sequence{};
    std::atomic<DWORD> result{STILL_ACTIVE};
    std::wstring path;
};
using Active = std::shared_ptr<Request>;

// Blocking. Run only on a background thread or in the standalone test.
bool Required(const std::wstring& path);
DWORD Run(const Active& request);
int Child(HINSTANCE instance, const std::wstring& input, bool passive, bool test);
}
