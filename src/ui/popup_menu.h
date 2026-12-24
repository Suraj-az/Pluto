// Pluto - the one popup menu of the app: right-click menus, drop-downs in Settings and Quick Edit, the tray menu.
// Draws an HMENU (the model: text, accelerators, checks, submenus, separators) in the same look as ui::Flyout and runs
// it modally like TrackPopupMenuEx. Use core/menu.h (class Menu) instead of calling this directly.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>

namespace glimpse::ui {

struct PopupOptions {
    bool dark = true;
    const RECT* dropFrom = nullptr;   // drop-down: the control's screen rectangle (list opens under it, or above)
    int minWidthPx = 0;               // drop-down: at least as wide as the control
    bool overControl = false;         // a list of choices opens over its control, the current choice exactly on it (as in Windows Settings)
    bool preferAbove = false;         // tray: open upwards from the point
};

// Returns the chosen command id, 0 = dismissed.
UINT TrackMenu(HMENU menu, HWND owner, POINT screenPt, const PopupOptions& opt);

// Tests: draws the menu (and its first submenu) into a PNG; nothing is shown.
bool SnapshotMenu(HMENU menu, bool dark, float scale, const std::wstring& png, bool choice = false, float minWidth = 0);

} // namespace glimpse::ui
