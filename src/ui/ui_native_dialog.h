#pragma once
#include "ui/ui.h"
#include "core/config.h"

namespace glimpse::ui {
// Native edit/list controls keep their keyboard and accessibility behavior.
// Use stock DC brushes so changing the look does not allocate GDI handles.
struct NativeDialogLook {
    Theme theme{};
    void Apply(HWND hwnd) {
        theme = MakeTheme(AppUsesDark(), nullptr, WindowRole::Dialog);
        ApplyWindowLook(hwnd, theme);
        InvalidateRect(hwnd, nullptr, TRUE);
    }
    INT_PTR Colors(UINT msg, WPARAM w) const {
        if (theme.highContrast) return FALSE;
        const bool field = msg == WM_CTLCOLOREDIT || msg == WM_CTLCOLORLISTBOX;
        if (!field && msg != WM_CTLCOLORSTATIC && msg != WM_CTLCOLORDLG && msg != WM_CTLCOLORBTN) return FALSE;
        auto rgb = [](const D2D1_COLOR_F& c) { return RGB(int(255*c.r), int(255*c.g), int(255*c.b)); };
        HDC dc = reinterpret_cast<HDC>(w);
        COLORREF bg = rgb(field ? theme.panel : theme.bg);
        SetTextColor(dc, rgb(theme.text));
        SetBkColor(dc, bg);
        SetDCBrushColor(dc, bg);
        return reinterpret_cast<INT_PTR>(GetStockObject(DC_BRUSH));
    }
};
}
