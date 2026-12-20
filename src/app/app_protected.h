// One-shot read-only preview. The file and lifetime are chosen by the broker.
// No command originating in this process is accepted by the broker.
#pragma once
#include <windows.h>
#include <atomic>
#include <memory>
#include <string>

namespace glimpse::app::protected_view {
constexpr UINT kFinished = WM_APP + 238;
constexpr UINT kOpened = WM_APP + 240;
struct Request {
    std::atomic<bool> cancelled{};
    DWORD generation{};
    HWND receiver{};
    bool passive{}, test{};
    std::wstring path;
};
using Active = std::shared_ptr<Request>;

// Blocking. Run only on a background thread or in the standalone test.
bool Required(const std::wstring& path);
DWORD Run(const Active& request);
int Child(HINSTANCE instance, const std::wstring& input, bool passive, bool test);
}
