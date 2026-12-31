// Pluto - popup menu. See popup_menu.h.
#include "popup_menu.h"
#include "menu_strings.h"
#include "ui.h"
#include "ui_tree.h"
#include "core/util.h"
#include <wincodec.h>
#include <windowsx.h>
#include <algorithm>
#include <cfloat>
#include <memory>
#include <vector>

namespace glimpse::ui {
namespace {

using Microsoft::WRL::ComPtr;

constexpr float kPadV = 4, kInset = 4, kSepH = 9, kMinW = 168, kMaxW = 440, kShadow = 12;
// A list of choices (combo box): Windows' own measures. Its text sits exactly over the text of the control.
constexpr float kChoiceH = 36, kChoicePad = 3, kChoiceInset = 5, kChoiceMaxH = 504;
constexpr UINT_PTR kTimer = 1, kAnimTimer = 2;

// Created for a menu, dropped with it: the resident process has no Direct2D of its own.
struct Res {
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> dw;
    Theme theme{};        // solid: the layered fallback and snapshots
    Theme glass{};        // rows on Desktop Acrylic (WindowRole::Transient)
    bool acrylic = false; // Windows gives transient popups Acrylic right now
    bool Init(bool dark, bool allowAcrylic = true) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.ReleaseAndGetAddressOf()))) return false;
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dw.ReleaseAndGetAddressOf())))) return false;
        theme = MakeTheme(dark, dw.Get());
        glass = MakeTheme(dark, dw.Get(), WindowRole::Transient);
        acrylic = allowAcrylic && glass.backdrop == kAcrylic;
        return true;
    }
};

struct Item {
    UINT id = 0;
    std::wstring text, accel, command;
    wchar_t mnemonic = 0, icon = 0;   // icon: Segoe Fluent glyph; text starts with "\x01<glyph>" (see edit::DropdownOption)
    bool enabled = true, checked = false, radio = false, sep = false, title = false;
    HMENU sub = nullptr;
};

// The icon of a command, by its words: the same command has the same icon in every menu of the app.
wchar_t IconOf(const std::wstring& text) {
    static const struct { const wchar_t* t; wchar_t g; bool prefix; } k[] = {
        // quick actions (core/quick_actions.h has the same glyphs for Explorer's menu); before the general words below
        {L"Quick actions", 0xE945, true}, {L"Quick Edit", 0xE70F, false}, {L"Play image sequence", 0xE768, false},
        {L"Pick a colour", 0xEF3C, false}, {L"Measure", 0xED5E, false}, {L"Convert to", 0xE8AB, false}, {L"Compress", 0xE73F, false}, {L"Resize", 0xE740, false},
        {L"Trim", 0xE78A, false}, {L"Save a frame", 0xE722, false}, {L"Save a snapshot", 0xE722, true}, {L"Remove audio", 0xE74F, false},
        {L"Remove location", 0xE7B7, true}, {L"Make a Reel", 0xE8EA, true}, {L"Make a waveform video", 0xE9D9, false},
        {L"Make a slideshow", 0xE786, false}, {L"Normalise loudness", 0xE767, false}, {L"Merge", 0xEA3C, true},
        {L"Show key and BPM", 0xEC4F, false}, {L"Combine into one PDF", 0xEA90, false}, {L"Batch rename", 0xE8AC, false},
        {L"Install", 0xE896, false}, {L"Load full scene", 0xF158, false}, {L"Back to the fast view", 0xF158, false},
        {L"Waveform", 0xE9D9, false}, {L"Centre the window", 0xE7F4, false},
        {L"Storage", 0xEDA2, false}, {L"More", 0xE712, false}, {L"Split into pages", 0xE8C6, false},
        // the video editor's clip / picture menus (same glyphs as its panel buttons)
        {L"Freeze frame", 0xE769, false}, {L"Detach audio", 0xE8D6, false}, {L"Clip settings", 0xE790, true}, {L"Add a marker", 0xE7C1, false},
        {L"Add a title", 0xE8D2, false}, {L"Insert at playhead", 0xE710, true},
        // the image and PDF editors' menus
        {L"Flip horizontal", 0xE7F7, false}, {L"Flip vertical", 0xE7F7, false}, {L"Crop", 0xE7A8, false}, {L"Adjust colours", 0xE790, false},
        {L"Background and padding", 0xE80A, false}, {L"Rotate all pages", 0xE72C, false}, {L"Move up", 0xE70E, false}, {L"Move down", 0xE70D, false},
        {L"Insert another PDF", 0xE710, true},
        {L"Open with", 0xE7AC, true}, {L"Open in browser", 0xE774, false}, {L"Open link", 0xE71B, false}, {L"Open in Explorer", 0xE838, false},
        {L"Open target folder", 0xE838, false}, {L"Open the guide", 0xE82D, false}, {L"Open", 0xE8E5, true}, {L"Show in folder", 0xE838, false},
        {L"Copy path", 0xE8C8, false}, {L"Copy", 0xE8C8, true}, {L"Properties", 0xE946, false}, {L"Info", 0xE946, false}, {L"Hide Info", 0xE946, false},
        {L"Full screen", 0xE740, false}, {L"Keep on top", 0xE718, false}, {L"Close", 0xE711, false}, {L"Preview", 0xE8FF, true}, {L"Find", 0xE721, true},
        {L"Select all", 0xE8B3, true}, {L"Select text", 0xE8D2, true}, {L"Zoom in", 0xE8A3, false}, {L"Zoom out", 0xE71F, false}, {L"Zoom to fit", 0xE9A6, false}, {L"Actual size (100%)", 0xE8A7, false},
        {L"Zoom", 0xE71E, false}, {L"Fit to view", 0xE9A6, false}, {L"Fit page", 0xE9A6, false}, {L"Fit width", 0xE9A6, false}, {L"Rotate left", 0xE777, false}, {L"Rotate right", 0xE72C, false},
        {L"Turntable", 0xE7AD, false}, {L"Set as desktop background", 0xE7F4, false}, {L"Pause", 0xE769, false}, {L"Play", 0xE768, false},
        {L"Loop", 0xE8EE, false}, {L"Speed", 0xEC4A, false}, {L"Audio track", 0xE8D6, false}, {L"Video track", 0xE714, false}, {L"Subtitles", 0xED1E, false},
        {L"Mute", 0xE74F, false}, {L"Unmute", 0xE767, false}, {L"Save", 0xE74E, true}, {L"Show timecode", 0xE916, false}, {L"Previous", 0xE76B, true},
        {L"Next", 0xE76C, true}, {L"Go to", 0xE8AD, true}, {L"Two pages", 0xE736, false}, {L"Connect textures", 0xE71B, true}, {L"Background", 0xE790, false},
        {L"Wireframe", 0xE809, false}, {L"Textures", 0xE8B9, false}, {L"Grid", 0xE80A, false}, {L"Bones", 0xF003, false}, {L"Animation", 0xE768, false},
        {L"Font size", 0xE8E9, false}, {L"Word wrap", 0xE751, false}, {L"Sort", 0xE8CB, true}, {L"Extract", 0xE8F4, true}, {L"Export", 0xEDE1, true}, {L"Install font", 0xE896, false},
        {L"Edit", 0xE70F, true}, {L"Rename", 0xE8AC, true}, {L"Delete", 0xE74D, true}, {L"Remove", 0xE74D, true}, {L"Settings", 0xE713, true}, {L"Guide", 0xE82D, true},
        {L"Pause Pluto", 0xE769, false}, {L"Resume Pluto", 0xE768, false}, {L"Quit", 0xE7E8, true}, {L"Exit", 0xE7E8, true}, {L"Cut", 0xE8C6, false}, {L"Paste", 0xE77F, true},
        {L"Undo", 0xE7A7, false}, {L"Redo", 0xE7A6, false}, {L"Split", 0xE8C6, true}, {L"Duplicate", 0xE8C8, true}, {L"Add", 0xE710, true}, {L"Reset", 0xE72C, true}, {L"Expand all", 0xE70D, false},
        {L"Collapse all", 0xE70E, false}, {L"Check for updates", 0xE895, false},
        {L"Resume", 0xE768, false}, {L"Welcome tour", 0xE82F, false}, {L"Shortcuts", 0xE765, false}, {L"Changelog", 0xE81C, false},   // tray menu: as in Settings
    };
    for (auto& e : k) {
        size_t n = wcslen(e.t);
        if (_wcsnicmp(text.c_str(), e.t, n)) continue;
        if (text.size() == n || e.prefix || text[n] == L'\u2026' || text[n] == L'.') return e.g;
    }
    return 0;
}
bool Destructive(const std::wstring& t) { return !_wcsnicmp(t.c_str(), L"Delete", 6) || !_wcsnicmp(t.c_str(), L"Uninstall", 9); }

std::vector<Item> ReadMenu(HMENU m) {
    std::vector<Item> out;
    int n = GetMenuItemCount(m);
    for (int i = 0; i < n; ++i) {
        wchar_t buf[512] = {};
        MENUITEMINFOW mi{sizeof mi};
        mi.fMask = MIIM_STRING | MIIM_SUBMENU | MIIM_FTYPE | MIIM_STATE | MIIM_ID | MIIM_DATA;
        mi.dwTypeData = buf;
        mi.cch = 511;
        if (!GetMenuItemInfoW(m, UINT(i), TRUE, &mi)) continue;
        Item it;
        it.sep = (mi.fType & MFT_SEPARATOR) != 0;
        if (!it.sep) {
            std::wstring s = buf;
            if (s.size() >= 2 && s[0] == L'\x01') { it.icon = s[1]; s.erase(0, 2); }
            size_t tab = s.find(L'\t');
            if (tab != std::wstring::npos) { it.accel = s.substr(tab + 1); s.resize(tab); }
            for (size_t k = 0; k < s.size(); ++k) {
                if (s[k] == L'&' && k + 1 < s.size()) {
                    if (s[k + 1] != L'&') it.mnemonic = (wchar_t)towupper(s[k + 1]);
                    ++k;
                }
                it.text += s[k];
            }
            if (auto label = msg::Command(mi.dwItemData)) {
                for (; *label; ++label) if (*label != L'&') it.command += *label;
            } else it.command = it.text;
            it.id = mi.wID;
            it.enabled = !(mi.fState & (MFS_DISABLED | MFS_GRAYED));
            it.checked = (mi.fState & MFS_CHECKED) != 0;
            it.radio = (mi.fType & MFT_RADIOCHECK) != 0;
            it.title = (mi.fState & MFS_DEFAULT) != 0;
            it.sub = mi.hSubMenu;
        }
        out.push_back(std::move(it));
    }
    while (!out.empty() && out.back().sep) out.pop_back();
    return out;
}

// Right-click menus get icons; drop-down lists keep what their owner gave them. A menu where hardly anything has one stays plain.
bool AddIcons(std::vector<Item>& v) {
    int n = 0, have = 0;
    for (auto& it : v) { if (it.sep || it.title) continue;
        if (it.icon || it.radio) return false; ++n; have += IconOf(it.command) != 0; }
    if (have < 2 || have * 3 < n) return false;
    for (auto& it : v) if (!it.sep && !it.title) it.icon = IconOf(it.command);
    return true;
}

// The program's logo as a bitmap, in the accent colour (ui::LogoBitmap: no WIC, no icon resource).
ComPtr<ID2D1Bitmap> AppIcon(ID2D1RenderTarget* rt, int px) { return LogoBitmap(rt, px); }

class Level {
public:
    std::vector<Item> items;
    HWND hwnd = nullptr;
    int hot = -1, openSub = -1;
    float scale = 1, w = 0, contentH = 0, viewH = 0, scroll = 0;
    bool checkCol = false, subCol = false, iconCol = false;
    bool shared = false;   // check mark and icon use one column (menus with icons by command)
    bool choice = false;   // the list of a combo box: the current choice has a filled row and an accent bar instead of a check mark
    int pxW = 0, pxH = 0;
    // on Desktop Acrylic the window has the size of the menu (Windows draws the material, corners, border and shadow); the
    // solid fallback is drawn with per-pixel alpha and has our own shadow margin around the panel.
    bool acrylic = false;
    float pad = kShadow;   // DIPs between the window edge and the panel: kShadow layered, 0 on Acrylic
    // Intro (DESIGN.md "Motion"): fade in + 8 DIP slide towards where it opens, Tok::DurMenu.
    int baseX = 0, baseY = 0, dir = 1;   // final window position; dir +1 opens downwards, -1 upwards
    double shownAt = 0;
    bool animating = false;
    float Intro() const { return shownAt > 0 && AnimationsEnabled() ? EaseOut(float((NowMs() - shownAt) / Tok::DurMenu)) : 1.f; }

    ~Level() {
        rt_.Reset();
        if (dib_) DeleteObject(dib_);
        if (dc_) DeleteDC(dc_);
        if (hwnd) DestroyWindow(hwnd);
    }
    float H(const Item& it) const { return it.sep ? kSepH : choice ? kChoiceH : Tok::RowH; }
    float PadV() const { return choice ? kChoicePad : kPadV; }
    float Inset() const { return choice ? kChoiceInset : kInset; }
    bool Selectable(int i) const { return i >= 0 && i < (int)items.size() && !items[i].sep && items[i].enabled; }

    void Measure(Res& r, float minW) {
        Painter p(nullptr, r.theme, r.dw.Get());
        float tw = 0, aw = 0;
        contentH = 2 * PadV();
        for (auto& it : items) {
            contentH += H(it);
            if (it.sep) continue;
            tw = std::max(tw, p.MeasureText(it.text, choice ? Tok::Body : Tok::Text, it.title ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL));
            if (!it.accel.empty()) aw = std::max(aw, p.MeasureText(it.accel, Tok::TextSm));
            checkCol |= it.checked;
            subCol |= it.sub != nullptr;
            iconCol |= it.icon != 0;
        }
        if (shared) { checkCol = false; iconCol = true; }
        if (choice) checkCol = false;
        float lead = (checkCol ? Tok::S2 + 16 + Tok::S2 : Tok::S3) + (iconCol ? 16 + Tok::S2 : 0);
        w = std::clamp(2 * Inset() + lead + std::ceil(tw) + (aw > 0 ? Tok::S5 + std::ceil(aw) : 0) + (subCol ? 28.f : Tok::S3), choice ? minW : std::max(kMinW, minW), std::max(kMaxW, minW));
    }
    void SetView(float maxH) {
        viewH = std::min(contentH, maxH);
        pxW = int((w + 2 * pad) * scale + 0.5f);
        pxH = int((viewH + 2 * pad) * scale + 0.5f);
    }
    float TopOf(int i) const { float y = PadV(); for (int k = 0; k < i; ++k) y += H(items[k]); return y; }
    int Hit(POINT screen) const {
        float x = (screen.x - baseX) / scale - pad, y = (screen.y - baseY) / scale - pad;   // where it ends up, also while it slides in
        if (x < 0 || x >= w || y < 0 || y >= viewH) return -2;   // not on this level
        y += scroll;
        float t = PadV();
        for (int i = 0; i < (int)items.size(); ++i) {
            float h = H(items[i]);
            if (y >= t && y < t + h) return items[i].sep ? -1 : i;
            t += h;
        }
        return -1;
    }
    void EnsureVisible(int i) {
        if (i < 0) return;
        float t = TopOf(i), b = t + H(items[i]);
        if (t - scroll < PadV()) scroll = t - PadV();
        if (b - scroll > viewH - PadV()) scroll = b - viewH + PadV();
        scroll = std::clamp(scroll, 0.f, contentH - viewH);
    }

    void Paint(ID2D1RenderTarget* rt, Res& r, float ox, float oy) {
        const Theme& th = acrylic ? r.glass : r.theme;
        Painter p(rt, th, r.dw.Get());
        D2D1_RECT_F panel = D2D1::RectF(ox, oy, ox + w, oy + viewH);
        if (!acrylic) p.Panel(panel, Tok::Radius, 1.f);   // on Acrylic, Windows supplies corners, border and shadow
        rt->PushAxisAlignedClip(D2D1::RectF(panel.left, panel.top + 1, panel.right, panel.bottom - 1), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        float y = panel.top + PadV() - scroll;
        for (int i = 0; i < (int)items.size(); ++i) {
            const Item& it = items[i];
            float h = H(it);
            if (it.sep) {
                p.FillRound(D2D1::RectF(panel.left + Tok::S3, y + h / 2, panel.right - Tok::S3, y + h / 2 + 1), 0, th.divider);
                y += h;
                continue;
            }
            const float air = choice ? (kChoiceH - 32) / 2 : 1;
            D2D1_RECT_F row = D2D1::RectF(panel.left + Inset(), y + air, panel.right - Inset(), y + h - air);
            if ((i == hot && it.enabled) || i == openSub) p.FillRound(row, Tok::RadiusSm, th.subtleHover);
            else if (choice && it.checked) p.FillRound(row, Tok::RadiusSm, th.subtlePressed);
            if (choice && it.checked) p.FillRound(D2D1::RectF(row.left, y + h / 2 - 8, row.left + 3, y + h / 2 + 8), 1.5f, th.accent);
            D2D1_COLOR_F fg = it.title ? th.text : !it.enabled ? th.textDisabled : Destructive(it.command) ? th.critical : th.text;
            float x = row.left + (checkCol ? Tok::S2 : Tok::S3);
            if (checkCol) {
                if (it.checked) p.Glyph(Icon::Check, D2D1::RectF(x, y, x + 16, y + h), 12.f, th.accent);
                x += 16 + Tok::S2;
            }
            if (iconCol) {
                if (shared && it.checked) p.Glyph(Icon::Check, D2D1::RectF(x, y, x + 16, y + h), Tok::Icon, th.accent);
                else if (it.icon == 2) {   // the app's own icon
                    if (!appIcon_) appIcon_ = AppIcon(rt, int(16 * scale + 0.5f));
                    if (appIcon_) rt->DrawBitmap(appIcon_.Get(), D2D1::RectF(x, y + (h - 16) / 2, x + 16, y + (h + 16) / 2));
                } else if (it.icon) p.Glyph(it.icon, D2D1::RectF(x, y, x + 16, y + h), Tok::Icon, fg);
                x += 16 + Tok::S2;
            }
            float right = row.right - (subCol ? 24.f : Tok::S3);
            float aw = it.accel.empty() ? 0 : p.MeasureText(it.accel, Tok::TextSm);
            p.Text(it.text, D2D1::RectF(x, y, right - (aw > 0 ? aw + Tok::S3 : 0), y + h), choice ? Tok::Body : Tok::Text, fg, 0,
                   it.title ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL);
            if (it.accel == L"●") {   // "something waits here" (tray: updates found): an accent dot instead of a shortcut
                float cy = y + h / 2;
                p.FillRound(D2D1::RectF(right - 9, cy - 3.5f, right - 2, cy + 3.5f), 3.5f, th.accent);
            } else if (aw > 0) p.Text(it.accel, D2D1::RectF(right - aw - 2, y, right, y + h), Tok::TextSm, it.enabled ? th.textDim : WithAlpha(th.textDim, 0.5f), 2);
            if (it.sub) p.Glyph(Icon::Right, D2D1::RectF(row.right - 22, y, row.right - 6, y + h), 10.f, th.textDim);
            y += h;
        }
        rt->PopAxisAlignedClip();
        if (contentH > viewH) {
            float H0 = viewH - 8, t = std::max(20.f, H0 * viewH / contentH), ty = panel.top + 4 + (H0 - t) * scroll / (contentH - viewH);
            p.ScrollThumb(D2D1::RectF(panel.right - 8, ty, panel.right, ty + t), false);
        }
    }
    void Render(Res& r) {
        if (!hwnd || pxW <= 0) return;
        if (!dc_) dc_ = CreateCompatibleDC(nullptr);
        if (!dib_) {
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof bi.bmiHeader;
            bi.bmiHeader.biWidth = pxW;
            bi.bmiHeader.biHeight = -pxH;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            dib_ = CreateDIBSection(dc_, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
            SelectObject(dc_, dib_);
        }
        if (!rt_) {
            auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f * scale, 96.f * scale);
            if (FAILED(r.d2d->CreateDCRenderTarget(&props, &rt_))) return;
            rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        }
        RECT rc{0, 0, pxW, pxH};
        rt_->BindDC(dc_, &rc);
        rt_->BeginDraw();
        rt_->Clear(acrylic ? r.glass.flyout : D2D1::ColorF(0, 0, 0, 0));
        Paint(rt_.Get(), r, pad, pad);
        if (FAILED(rt_->EndDraw())) { rt_.Reset(); return; }
        if (acrylic) PresentPopup(hwnd, dc_, pxW, pxH);
        Place();
        if (IsWindowVisible(hwnd)) DescriptionChanged(hwnd);
    }
    void Describe(std::vector<Node>& out, bool active) const {
        for (int i = 0; i < (int)items.size(); ++i) {
            const Item& it = items[i];
            if (it.sep) continue;
            Node n;
            n.id = i + 1;
            n.role = NodeRole::MenuItem;
            n.name = it.text;
            if (it.accel == L"●") n.help = L"New";
            else n.keys = it.accel;
            n.enabled = it.enabled;
            n.on = it.checked;
            n.popup = it.sub != nullptr;
            n.focused = active && i == hot;
            const float t = TopOf(i) - scroll;
            n.hidden = t + H(it) <= 0 || t >= viewH;
            n.rect = {LONG(pad * scale), LONG((pad + t) * scale), LONG((pad + w) * scale), LONG((pad + t + H(it)) * scale)};
            out.push_back(std::move(n));
        }
    }
    // The finished menu at its place in the intro: also called alone for every intro frame, so a frame costs next to nothing.
    void Place() {
        const float in = Intro();
        if (acrylic) { PlacePopup(hwnd, baseX, baseY, dir, scale, in); return; }
        if (!dib_) return;
        POINT src{0, 0};
        SIZE sz{pxW, pxH};
        BLENDFUNCTION bf{AC_SRC_OVER, 0, BYTE(255 * in + 0.5f), AC_SRC_ALPHA};
        POINT dst{baseX, baseY - dir * int((1.f - in) * Tok::S2 * scale + 0.5f)};
        UpdateLayeredWindow(hwnd, nullptr, &dst, &sz, dc_, &src, 0, &bf, ULW_ALPHA);
    }

private:
    HDC dc_ = nullptr;
    HBITMAP dib_ = nullptr;
    ComPtr<ID2D1DCRenderTarget> rt_;
    ComPtr<ID2D1Bitmap> appIcon_;
};

float ScaleAt(POINT pt) {
    if (float t = TestScale(); t > 0) return t;
    UINT x = 96, y = 96;
    using Fn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    if (HMODULE sc = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
        if (auto fn = reinterpret_cast<Fn>(GetProcAddress(sc, "GetDpiForMonitor"))) fn(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), 0, &x, &y);
    return x / 96.f;
}

class Tracker {
public:
    Tracker(HWND owner, const PopupOptions& o) : owner_(owner), opt_(o) {}
    UINT Run(HMENU menu, POINT pt) {
        if (!res_.Init(opt_.dark)) return 0;
        Register();
        const POINT anchor = opt_.dropFrom ? POINT{opt_.dropFrom->left, opt_.dropFrom->bottom} : pt;
        scale_ = ScaleAt(anchor) * TextScale();
        if (!Open(menu, pt, opt_.dropFrom, false)) return 0;
        Level& root = *levels_[0];
        if (opt_.dropFrom && !root.choice)
            for (int i = 0; i < (int)root.items.size(); ++i) if (root.items[i].checked) { root.hot = i; root.EnsureVisible(i); break; }
        root.Render(res_);
        SetCapture(root.hwnd);
        // With the capture held Windows stops choosing the pointer: whatever showed when the menu opened (a resize
        // arrow from a window or taskbar edge) would stay. Set the arrow now and on every move (see Mouse).
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        SetTimer(root.hwnd, kTimer, 60, nullptr);
        StartAnim();
        GetCursorPos(&lastMouse_);
        DWORD self = GetCurrentProcessId();
        MSG m{};
        bool captured = GetCapture() == root.hwnd;
        while (!done_ && GetMessageW(&m, nullptr, 0, 0) > 0) {
            if (m.message >= WM_MOUSEFIRST && m.message <= WM_MOUSELAST) { Mouse(m); continue; }
            if (m.message >= WM_NCMOUSEMOVE && m.message <= WM_NCXBUTTONDBLCLK) continue;
            if (m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN) { Key(UINT(m.wParam)); continue; }
            if (m.message == WM_KEYUP || m.message == WM_SYSKEYUP || m.message == WM_CHAR || m.message == WM_SYSCHAR) continue;
            if (m.message == WM_TIMER && m.hwnd == root.hwnd && m.wParam == kAnimTimer) { AnimTick(); continue; }
            if (m.message == WM_PAINT) {   // Acrylic levels have a surface of their own: draw it again
                Level* acr = nullptr;
                for (auto& l : levels_) if (l->hwnd == m.hwnd && l->acrylic) acr = l.get();
                if (acr) { PAINTSTRUCT ps; BeginPaint(m.hwnd, &ps); EndPaint(m.hwnd, &ps); acr->Render(res_); continue; }
            }
            if (m.message == WM_TIMER && m.hwnd == root.hwnd && m.wParam == kTimer) {
                DWORD pid = 0;
                GetWindowThreadProcessId(GetForegroundWindow(), &pid);
                if (pid && pid != self && NowMs() - opened_ > 400) done_ = true;   // switched to another app
                if (captured && GetCapture() != root.hwnd) done_ = true;
                HoverSub();
                continue;
            }
            TranslateMessage(&m);
            DispatchMessageW(&m);
            if (!IsWindow(root.hwnd)) break;
            if (owner_ && !IsWindow(owner_)) done_ = true;
        }
        if (m.message == WM_QUIT) PostQuitMessage(int(m.wParam));
        KillTimer(root.hwnd, kTimer);
        KillFrameTimer(root.hwnd, kAnimTimer);
        if (GetCapture() == root.hwnd) ReleaseCapture();
        while (!levels_.empty()) levels_.pop_back();
        return result_;
    }

private:
    static LRESULT CALLBACK AcrylicProc(HWND h, UINT m, WPARAM w, LPARAM l) {
        if (m == WM_ERASEBKGND) return 1;   // never paint over the material
        if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        return DefWindowProcW(h, m, w, l);
    }
    static void Register() {
        static ATOM a = [] {
            WNDCLASSEXW wc{sizeof wc};
            wc.lpfnWndProc = DefWindowProcW;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.lpszClassName = L"PlutoMenu";
            RegisterClassExW(&wc);
            wc.lpfnWndProc = AcrylicProc;
            wc.style = CS_DROPSHADOW;
            wc.lpszClassName = L"PlutoMenuAcrylic";
            return RegisterClassExW(&wc);
        }();
        (void)a;
    }
    bool Open(HMENU menu, POINT pt, const RECT* from, bool sub) {
        auto l = std::make_unique<Level>();
        l->items = ReadMenu(menu);
        if (l->items.empty()) return false;
        if (!opt_.dropFrom) l->shared = AddIcons(l->items);
        l->scale = scale_;
        l->choice = !sub && opt_.dropFrom && opt_.overControl;
        if (l->choice) for (int i = 0; i < (int)l->items.size(); ++i) if (l->items[i].checked) { l->hot = i; break; }
        l->acrylic = res_.acrylic;
        l->pad = l->acrylic ? 0.f : kShadow;
        HMONITOR mon = from ? MonitorFromRect(from, MONITOR_DEFAULTTONEAREST) : MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(mon, &mi);
        RECT wa = mi.rcWork;
        l->Measure(res_, sub ? 0 : opt_.minWidthPx / scale_ + (l->choice ? 2 * kChoiceInset : 0));
        l->SetView(std::min((wa.bottom - wa.top) / scale_ - 16, l->choice ? kChoiceMaxH : FLT_MAX));
        int sh = int(l->pad * scale_), pw = l->pxW - 2 * sh, ph = l->pxH - 2 * sh, x, y;
        if (sub) {   // beside the parent row
            x = from->right - int(4 * scale_);
            if (x + pw > wa.right) x = from->left - pw + int(4 * scale_);
            y = from->top - int(kPadV * scale_);
        } else if (l->choice) {   // the current choice (the first one if there is none) exactly over the control
            const int at = std::max(l->hot, 0);
            const float mid = l->TopOf(at) + l->H(l->items[at]) / 2;
            l->scroll = std::clamp(mid - l->viewH / 2, 0.f, l->contentH - l->viewH);
            x = from->left - int(kChoiceInset * scale_ + 0.5f);
            y = (from->top + from->bottom) / 2 - int((mid - l->scroll) * scale_ + 0.5f);
        } else if (from) {
            int gap = int(2 * scale_), below = wa.bottom - from->bottom - gap, above = from->top - wa.top - gap;
            x = from->left;
            if (ph <= below || below >= above) {
                if (ph > below) { l->SetView(below / scale_); ph = l->pxH - 2 * sh; }
                y = from->bottom + gap;
            } else {
                if (ph > above) { l->SetView(above / scale_); ph = l->pxH - 2 * sh; }
                y = from->top - gap - ph;
            }
        } else {
            x = pt.x;
            if (x + pw > wa.right) x = pt.x - pw;
            y = opt_.preferAbove || pt.y + ph > wa.bottom ? pt.y - ph : pt.y;
            if (y < wa.top) y = std::min(int(pt.y), int(wa.bottom) - ph);
        }
        x = std::clamp(x, (int)wa.left, std::max((int)wa.left, (int)wa.right - pw));
        y = std::clamp(y, (int)wa.top, std::max((int)wa.top, (int)wa.bottom - ph));
        if (l->acrylic) {
            l->hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"PlutoMenuAcrylic", L"", WS_POPUP, x, y,
                                      l->pxW, l->pxH, owner_, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (l->hwnd && !ApplyTransientLook(l->hwnd, opt_.dark)) {   // DWM said no: this menu goes solid
                DestroyWindow(l->hwnd);
                l->hwnd = nullptr;
                res_.acrylic = l->acrylic = false;
                l->pad = kShadow;
                l->SetView(l->viewH);
                sh = int(kShadow * scale_);
            }
        }
        if (!l->hwnd)
            l->hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"PlutoMenu", L"", WS_POPUP, x - sh, y - sh,
                                      l->pxW, l->pxH, owner_, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!l->hwnd) return false;
        l->baseX = x - sh; l->baseY = y - sh;
        l->dir = l->choice ? 0 : (from && !sub && y < from->top) || (!from && y < pt.y) ? -1 : 1;
        // Shown invisible, then drawn, then the clock starts: the first visible frame is already the finished menu.
        l->shownAt = NowMs() + 1000;
        if (l->acrylic) PlacePopup(l->hwnd, l->baseX, l->baseY, l->dir, l->scale, 0);
        else l->Render(res_);
        ShowWindow(l->hwnd, SW_SHOWNOACTIVATE);
        if (l->acrylic) l->Render(res_);
        l->shownAt = NowMs();
        Level* raw = l.get();
        levels_.push_back(std::move(l));
        DescribeWindow(raw->hwnd, {L"Menu", TreeKind::Menu, [this, raw](std::vector<Node>& out) { raw->Describe(out, !levels_.empty() && levels_.back().get() == raw); },
                                   [this, raw](int id, NodeAct act, double, const std::wstring&) {
                                       for (size_t k = 0; k < levels_.size(); ++k) {
                                           if (levels_[k].get() != raw || id < 1 || id > (int)raw->items.size()) continue;
                                           if (act == NodeAct::Press) Choose(k, id - 1);
                                           else if (raw->Selectable(id - 1)) { raw->hot = id - 1; raw->EnsureVisible(id - 1); raw->Render(res_); }
                                           return;
                                       }
                                   }});
        DescriptionChanged(raw->hwnd);
        opened_ = NowMs();
        if (levels_.size() > 1) { levels_.back()->animating = true; if (!animTimer_ && AnimationsEnabled()) { SetFrameTimer(levels_[0]->hwnd, kAnimTimer); animTimer_ = true; } }
        return true;
    }
    // Intro frames for the levels that are still appearing; the timer runs only while one is.
    void AnimTick() {
        bool any = false;
        for (auto& l : levels_) if (l->Intro() < 1.f || l->animating) { l->Place(); l->animating = l->Intro() < 1.f; any |= l->animating; }
        if (!any && animTimer_ && !levels_.empty()) { KillFrameTimer(levels_[0]->hwnd, kAnimTimer); animTimer_ = false; }
    }
    void StartAnim() {
        if (animTimer_ || levels_.empty() || !AnimationsEnabled()) return;
        levels_.back()->animating = true;
        SetFrameTimer(levels_[0]->hwnd, kAnimTimer);   // in step with the display
        animTimer_ = true;
    }
    void CloseTo(size_t n) {   // keep n levels
        while (levels_.size() > n) levels_.pop_back();
        if (!levels_.empty()) { levels_.back()->openSub = -1; levels_.back()->Render(res_); }
    }
    void OpenSub(size_t li, bool select) {
        Level& l = *levels_[li];
        if (l.hot < 0 || !l.Selectable(l.hot) || !l.items[l.hot].sub) return;
        if (l.openSub == l.hot && levels_.size() > li + 1) { if (select) SelectFirst(*levels_[li + 1]); return; }
        CloseTo(li + 1);
        RECT wr{l.baseX, l.baseY, l.baseX + l.pxW, l.baseY + l.pxH};
        int sh = int(l.pad * scale_);
        float t = l.TopOf(l.hot) - l.scroll;
        RECT row{wr.left + sh, wr.top + sh + int(t * scale_), wr.right - sh, wr.top + sh + int((t + Tok::RowH) * scale_)};
        if (Open(l.items[l.hot].sub, {}, &row, true)) {
            l.openSub = l.hot;
            l.Render(res_);
            if (select) SelectFirst(*levels_.back());
        }
    }
    void SelectFirst(Level& l) {
        for (int i = 0; i < (int)l.items.size(); ++i) if (l.Selectable(i)) { l.hot = i; break; }
        l.Render(res_);
    }
    void Choose(size_t li, int i) {
        Level& l = *levels_[li];
        if (!l.Selectable(i)) return;
        if (l.items[i].sub) { l.hot = i; OpenSub(li, true); return; }
        result_ = l.items[i].id;
        done_ = true;
    }
    void HoverSub() {   // submenus open after a short rest of the pointer
        if (hoverLevel_ < 0 || hoverLevel_ >= (int)levels_.size() || NowMs() - hoverAt_ < 180) return;
        Level& l = *levels_[hoverLevel_];
        int li = hoverLevel_;
        hoverLevel_ = -1;
        if (l.hot >= 0 && l.Selectable(l.hot) && l.items[l.hot].sub) OpenSub(size_t(li), false);
        else if (l.openSub >= 0 && l.hot != l.openSub) CloseTo(size_t(li) + 1);
    }
    void Mouse(const MSG& m) {
        POINT pt = m.pt;
        if (m.message == WM_MOUSEWHEEL) {
            for (size_t k = levels_.size(); k-- > 0;) {
                Level& l = *levels_[k];
                if (l.Hit(pt) == -2 || l.contentH <= l.viewH) continue;
                l.scroll = std::clamp(l.scroll - GET_WHEEL_DELTA_WPARAM(m.wParam) / 120.f * 2 * Tok::RowH, 0.f, l.contentH - l.viewH);
                l.Render(res_);
                break;
            }
            return;
        }
        int hitLevel = -1, hit = -2;
        for (size_t k = levels_.size(); k-- > 0;) {
            hit = levels_[k]->Hit(pt);
            if (hit != -2) { hitLevel = int(k); break; }
        }
        bool down = m.message == WM_LBUTTONDOWN || m.message == WM_RBUTTONDOWN || m.message == WM_MBUTTONDOWN;
        bool up = m.message == WM_LBUTTONUP || m.message == WM_RBUTTONUP;
        if (m.message == WM_MOUSEMOVE) {
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));   // captured: nobody else sets the pointer (see Run)
            if (pt.x == lastMouse_.x && pt.y == lastMouse_.y) return;   // no real move: keep a keyboard selection
            lastMouse_ = pt;
            moved_ = true;
            if (hitLevel >= 0) {
                Level& l = *levels_[hitLevel];
                int h = l.Selectable(hit) ? hit : -1;
                if (h != l.hot) { l.hot = h; l.Render(res_); hoverLevel_ = hitLevel; hoverAt_ = NowMs(); }
            }
            return;
        }
        if (down) {
            if (hitLevel < 0) done_ = true;   // click outside: close, and the click is not passed on (like Windows menus)
            else pressed_ = true;
            return;
        }
        if (up) {
            // The release of the click that opened the menu must not choose: only after a press here, or a drag onto an item.
            if (hitLevel >= 0 && hit >= 0 && (pressed_ || (moved_ && NowMs() - opened_ > 350))) Choose(size_t(hitLevel), hit);
            pressed_ = false;
        }
    }
    void Key(UINT vk) {
        size_t li = levels_.size() - 1;
        Level& l = *levels_[li];
        int n = (int)l.items.size();
        auto step = [&](int from, int dir) {
            for (int k = 0, i = from; k < n; ++k) { i = (i + dir + n) % n; if (l.Selectable(i)) return i; }
            return from;
        };
        auto move = [&](int i) { l.hot = i; l.EnsureVisible(i); l.Render(res_); };
        switch (vk) {
        case VK_ESCAPE: if (li > 0) CloseTo(li); else done_ = true; return;
        case VK_MENU: case VK_F10: done_ = true; return;
        case VK_LEFT: if (li > 0) CloseTo(li); return;
        case VK_RIGHT: if (l.hot >= 0 && l.items[l.hot].sub) OpenSub(li, true); return;
        case VK_DOWN: case VK_TAB: move(step(l.hot < 0 ? n - 1 : l.hot, 1)); return;
        case VK_UP: move(step(l.hot < 0 ? 0 : l.hot, -1)); return;
        case VK_HOME: move(step(n - 1, 1)); return;
        case VK_END: move(step(0, -1)); return;
        case VK_RETURN: case VK_SPACE: if (l.hot >= 0) Choose(li, l.hot); return;
        }
        wchar_t c = (wchar_t)towupper((wchar_t)MapVirtualKeyW(vk, MAPVK_VK_TO_CHAR));
        if (!c) return;
        for (int i = 0; i < n; ++i) if (l.Selectable(i) && l.items[i].mnemonic == c) { Choose(li, i); return; }
        for (int k = 1; k <= n; ++k) {
            int i = ((l.hot < 0 ? -1 : l.hot) + k + n) % n;
            if (l.Selectable(i) && !l.items[i].text.empty() && towupper(l.items[i].text[0]) == c) { move(i); return; }
        }
    }

    HWND owner_;
    PopupOptions opt_;
    Res res_;
    float scale_ = 1;
    std::vector<std::unique_ptr<Level>> levels_;
    bool done_ = false, pressed_ = false, moved_ = false;
    UINT result_ = 0;
    POINT lastMouse_{};
    int hoverLevel_ = -1;
    double hoverAt_ = 0, opened_ = 0;
    bool animTimer_ = false;
};

} // namespace

UINT TrackMenu(HMENU menu, HWND owner, POINT pt, const PopupOptions& opt) {
    Tracker t(owner, opt);
    return t.Run(menu, pt);
}

bool SnapshotMenu(HMENU menu, bool dark, float scale, const std::wstring& png, bool choice, float minWidth) {
    Res r;
    ComPtr<IWICImagingFactory> wic;
    if (!r.Init(dark, false) || FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return false;
    Level a, b;
    a.items = ReadMenu(menu);
    a.scale = b.scale = scale;
    for (int i = 0; i < (int)a.items.size(); ++i) if (a.items[i].sub && b.items.empty()) { b.items = ReadMenu(a.items[i].sub); a.openSub = i; }
    a.choice = choice;
    a.shared = !choice && AddIcons(a.items);
    b.shared = AddIcons(b.items);
    a.Measure(r, choice ? minWidth + 2 * kChoiceInset : 0);
    a.SetView(2000);
    if (!b.items.empty()) { b.Measure(r, 0); b.SetView(2000); }
    for (int i = 0; i < (int)a.items.size(); ++i) if (a.Selectable(i) && (!choice || a.items[i].checked)) { a.hot = i; break; }
    float W = a.w + (b.items.empty() ? 0 : b.w) + 2 * kShadow, H = std::max(a.viewH, b.items.empty() ? 0 : a.TopOf(a.openSub) + b.viewH) + 2 * kShadow;
    ComPtr<IWICBitmap> bmp;
    ComPtr<ID2D1RenderTarget> rt;
    UINT pw = UINT(W * scale), ph = UINT(H * scale);
    wic->CreateBitmap(pw, ph, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp);
    if (!bmp || FAILED(r.d2d->CreateWicBitmapRenderTarget(bmp.Get(), D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, {}, 96 * scale, 96 * scale), &rt))) return false;
    rt->BeginDraw();
    rt->Clear(r.theme.bg);
    a.Paint(rt.Get(), r, kShadow, kShadow);
    if (!b.items.empty()) b.Paint(rt.Get(), r, kShadow + a.w - 4, kShadow + a.TopOf(a.openSub) - kPadV);
    if (FAILED(rt->EndDraw())) return false;
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapEncoder> en;
    ComPtr<IWICBitmapFrameEncode> fr;
    if (FAILED(wic->CreateStream(&st)) || FAILED(st->InitializeFromFilename(png.c_str(), GENERIC_WRITE)) ||
        FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &en)) || FAILED(en->Initialize(st.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(en->CreateNewFrame(&fr, nullptr)) || FAILED(fr->Initialize(nullptr)) || FAILED(fr->WriteSource(bmp.Get(), nullptr)) || FAILED(fr->Commit()))
        return false;
    return SUCCEEDED(en->Commit());
}

} // namespace glimpse::ui
