#pragma once
#include <windows.h>
#include <string_view>

namespace glimpse::shell::detail {

// During a switch the old tab may still exist. Child order is not evidence of focus.
struct TabChoice {
    HWND visible = nullptr, focused = nullptr;
    bool ambiguous = false;
    void Add(HWND window, bool shown, bool focus) {
        if (!shown) return;
        if (focus) focused = window;
        if (visible) ambiguous = true;
        visible = window;
    }
    HWND Pick() const { return focused ? focused : ambiguous ? nullptr : visible; }
};

// SelectItem takes just the last PIDL component. Never select the same name in
// an unrelated folder if a navigation job outlives its original Explorer tab.
inline bool MatchesParent(std::wstring_view folder, std::wstring_view path) {
    if (folder.empty()) return true; // desktop and virtual views have no single parent
    while (!folder.empty() && folder.back() == L'\\') folder.remove_suffix(1);
    auto end = path.rfind(L'\\');
    return end == folder.size() && end && end + 1 < path.size() &&
        CompareStringOrdinal(folder.data(), int(end), path.data(), int(end), TRUE) == CSTR_EQUAL;
}
}
