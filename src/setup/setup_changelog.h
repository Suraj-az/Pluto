// PlutoSetup - the Changelog window: a separate, resizable top-level window listing every release (src/ui/changelog_view.h).
#pragma once
#include "setup/setup_ui.h"

namespace glimpse::setup {

struct ChangelogEnv {
    HINSTANCE inst = nullptr;
    ID2D1Factory1* d2d = nullptr;
    IDWriteFactory* dw = nullptr;
    IWICImagingFactory* wic = nullptr;
    Skin skin;
    std::wstring installed, target;   // the version on this PC ("" = none or unknown) and the one this setup would install
};

// Opens the window (or brings the open one to the front). `near` = the window to appear over (may be null).
HWND ShowChangelogWindow(const ChangelogEnv& env, HWND nearWnd);
void CloseChangelogWindow();
void SetChangelogVersions(const std::wstring& installed, const std::wstring& target);   // an open window follows a finished setup
void SetChangelogSkin(const Skin& s);   // Windows switched between light and dark

// Test: draws the window content (w x h DIPs at `scale`) into a PNG. mode 0 = top, 1 = scrolled to the very end.
// `report` receives the number of entries, how many were drawn while paging through, and whether the last one is reachable.
bool RenderChangelogPng(const ChangelogEnv& env, int w, int h, float scale, const std::wstring& query, int mode, const std::wstring& png,
                        std::wstring& report);

} // namespace glimpse::setup
