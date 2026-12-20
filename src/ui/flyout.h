// Pluto - flyout list: the dropdown used by every control bar and title-bar button (fps, speed, audio /
// subtitle tracks, 3D background, animation clip, Open with ...). Same acrylic pill look as the overlays, so bars
// never open an old-style native menu. Right-click context menus stay native Windows 11 menus (core/menu.h).
//
//   ui::Flyout::Show(host, host.Window(), buttonRectScreenPx, {
//       {1, L"23.976 fps", 0, fps == 23.976}, {2, L"24 fps", 0, fps == 24}, {0, L"", 0, false, true, true}, ...},
//       [this](int id) { SetFps(id); });
//
// One flyout at a time. It never takes focus: the host routes Up / Down / Home / End / Enter / Esc to it first
// (RouteKey). It closes on a pick, Esc, a click anywhere else, or when the preview hides (CloseAll).
#pragma once
#include "core/previewer.h"
#include <functional>
#include <string>
#include <vector>

namespace glimpse::ui {

struct FlyoutItem {
    int id = 0;
    std::wstring text;
    wchar_t icon = 0;           // Segoe Fluent glyph, or 0
    bool checked = false;       // check mark (radio / toggle state)
    bool separator = false;     // a divider line instead of an item
    bool enabled = true;
    std::wstring hint;          // right-aligned dim text (shortcut, "default")
    HICON hicon = nullptr;      // app icon instead of a glyph (Open with list); the flyout copies it
    bool header = false;        // small dim section title, not selectable
};

class Flyout {
public:
    // anchor: the button's rect in screen pixels; the list opens below it, or above when there is no room.
    static void Show(IHost& host, HWND owner, const RECT& anchorScreenPx, std::vector<FlyoutItem> items,
                     std::function<void(int id)> onPick, std::function<void()> onClose = nullptr);
    static bool IsOpen();
    static bool RouteKey(UINT vk);   // host: call first in its key handler; true = consumed
    static void CloseAll();
    // Tests (--script "flyout:<text>"): pick the open flyout's first enabled item with that text (case-insensitive).
    static bool PickForTest(const std::wstring& text);
    // --snap captures: blend the open flyout (a separate layered window) into a capture of the owner.
    static void Composite(HDC dst, POINT dstOriginScreen);
};

} // namespace glimpse::ui
