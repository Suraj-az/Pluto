#include "menu.h"
#include "ui/menu_strings.h"
#include "util.h"
#include "ui/popup_menu.h"
#include "ui/ui.h"
#include <uxtheme.h>

namespace glimpse {

namespace {
std::wstring g_testChoice;
bool g_testArmed = false;
bool g_testMode = false, g_dark = true;
std::wstring g_snapPng;
std::wstring g_lastItems;

std::wstring Clean(std::wstring s) {
    size_t tab = s.find(L'\t');
    if (tab != std::wstring::npos) s.resize(tab);
    std::wstring out;
    for (wchar_t c : s) if (c != L'&') out += c;
    return out;
}

void Collect(HMENU m, std::wstring& list, const std::wstring& prefix) {
    int n = GetMenuItemCount(m);
    for (int i = 0; i < n; ++i) {
        wchar_t buf[256] = {};
        MENUITEMINFOW mi{sizeof mi};
        mi.fMask = MIIM_STRING | MIIM_SUBMENU | MIIM_FTYPE;
        mi.dwTypeData = buf; mi.cch = 255;
        if (!GetMenuItemInfoW(m, i, TRUE, &mi) || (mi.fType & MFT_SEPARATOR)) continue;
        std::wstring t = prefix + Clean(buf);
        if (!list.empty()) list += L"|";
        list += t;
        if (mi.hSubMenu) Collect(mi.hSubMenu, list, t + L" > ");
    }
}

UINT Find(HMENU m, const std::wstring& want) {
    int n = GetMenuItemCount(m);
    for (int i = 0; i < n; ++i) {
        wchar_t buf[256] = {};
        MENUITEMINFOW mi{sizeof mi};
        mi.fMask = MIIM_STRING | MIIM_SUBMENU | MIIM_FTYPE | MIIM_ID | MIIM_STATE | MIIM_DATA;
        mi.dwTypeData = buf; mi.cch = 255;
        if (!GetMenuItemInfoW(m, i, TRUE, &mi) || (mi.fType & MFT_SEPARATOR)) continue;
        if (mi.hSubMenu) {
            if (UINT id = Find(mi.hSubMenu, want)) return id;
        } else if (!(mi.fState & MFS_DISABLED)) {
            const auto label = msg::Command(mi.dwItemData);
            if (_wcsicmp(Clean(buf).c_str(), want.c_str()) &&
                (!label || _wcsicmp(Clean(label).c_str(), want.c_str()))) continue;
            return mi.wID;
        }
    }
    return 0;
}
} // namespace

Menu::Menu() : h_(CreatePopupMenu()) {}
Menu::~Menu() {
    // Submenus are destroyed together with their parent HMENU; detach ours first so the
    // unique_ptr destructors don't double-destroy.
    for (auto& s : subs_) s->h_ = nullptr;
    if (h_) DestroyMenu(h_);
}

void Menu::Add(UINT id, const std::wstring& text, const wchar_t* accel, bool enabled, bool checked) {
    std::wstring t = text;
    if (accel && *accel) {
        t += L"\t" + std::wstring(accel);
        if (g_testMode && _wgetenv(L"PLUTO_TEST_MENU_KEYS")) Log(L"menu key: %s | %s", text.c_str(), accel);
    }
    AppendMenuW(h_, MF_STRING | (enabled ? 0 : MF_GRAYED) | (checked ? MF_CHECKED : 0), id, t.c_str());
    lastWasSeparator_ = false;
}

void Menu::Add(UINT id, msg::Id key, const std::wstring& accel, bool enabled, bool checked) {
    Add(id, msg::Get(key), accel.c_str(), enabled, checked);
    msg::Tag(h_, id, key);
}

void Menu::Radio(UINT id, const std::wstring& text, bool selected, bool enabled) {
    Add(id, text, nullptr, enabled, false);
    if (selected) {
        MENUITEMINFOW mi{sizeof mi};
        mi.fMask = MIIM_FTYPE | MIIM_STATE;
        mi.fType = MFT_RADIOCHECK;
        mi.fState = MFS_CHECKED | (enabled ? 0 : MFS_DISABLED);
        SetMenuItemInfoW(h_, id, FALSE, &mi);
    }
}

void Menu::Separator() {
    if (lastWasSeparator_) return;     // never two in a row / at the top
    AppendMenuW(h_, MF_SEPARATOR, 0, nullptr);
    lastWasSeparator_ = true;
}

Menu& Menu::Sub(const std::wstring& text, bool enabled) {
    subs_.push_back(std::make_unique<Menu>());
    Menu& s = *subs_.back();
    AppendMenuW(h_, MF_POPUP | (enabled ? 0 : MF_GRAYED), (UINT_PTR)s.h_, text.c_str());
    lastWasSeparator_ = false;
    return s;
}

bool Menu::Empty() const { return GetMenuItemCount(h_) == 0; }

UINT Menu::Show(HWND owner, POINT pt) { return Run(owner, pt, nullptr); }
UINT Menu::ShowDropDown(HWND owner, const RECT& control, bool over) { return Run(owner, POINT{control.left, control.bottom}, &control, over); }

UINT Menu::Run(HWND owner, POINT pt, const RECT* dropFrom, bool over) {
    // Drop a trailing separator.
    int n = GetMenuItemCount(h_);
    if (n > 0) {
        MENUITEMINFOW mi{sizeof mi};
        mi.fMask = MIIM_FTYPE;
        if (GetMenuItemInfoW(h_, n - 1, TRUE, &mi) && (mi.fType & MFT_SEPARATOR)) DeleteMenu(h_, n - 1, MF_BYPOSITION);
    }
    g_lastItems.clear();
    Collect(h_, g_lastItems, L"");
    if (!g_snapPng.empty()) {
        const float sc = (TestScale() > 0 ? TestScale() : 1.25f) * ui::TextScale();
        bool ok = ui::SnapshotMenu(h_, g_dark, sc, g_snapPng, over, dropFrom ? (dropFrom->right - dropFrom->left) / sc : 0);
        Log(L"menu snapshot %s: %s", ok ? L"ok" : L"FAILED", g_snapPng.c_str());
        g_snapPng.clear();
        return 0;
    }
    if (g_testArmed) {
        g_testArmed = false;
        UINT id = Find(h_, g_testChoice);
        Log(L"menu (scripted '%s' -> %u): %s", g_testChoice.c_str(), id, g_lastItems.c_str());
        return id;
    }
    if (g_testMode) {   // tests must never leave a real menu waiting on the user's screen
        Log(L"menu (test mode, dismissed): %s", g_lastItems.c_str());
        return 0;
    }
    SetForegroundWindow(owner);
    ui::PopupOptions o;
    o.dark = g_dark;
    o.dropFrom = dropFrom;
    o.overControl = over;
    if (dropFrom) o.minWidthPx = dropFrom->right - dropFrom->left;
    UINT id = ui::TrackMenu(h_, owner, pt, o);
    PostMessageW(owner, WM_NULL, 0, 0);
    return id;
}

void SetMenuTestSnapshot(const std::wstring& png) { g_snapPng = png; }

void SetMenuDarkMode(bool dark, HWND wnd) {
    g_dark = dark;
    // Undocumented but stable since Windows 10 1903 (used by Explorer, Notepad++, VS Code...):
    // uxtheme ordinal 135 SetPreferredAppMode, 133 AllowDarkModeForWindow, 136 FlushMenuThemes.
    static HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!ux) return;
    using SetModeFn = int(WINAPI*)(int);
    using AllowFn = bool(WINAPI*)(HWND, bool);
    using FlushFn = void(WINAPI*)();
    auto setMode = (SetModeFn)GetProcAddress(ux, MAKEINTRESOURCEA(135));
    auto allow = (AllowFn)GetProcAddress(ux, MAKEINTRESOURCEA(133));
    auto flush = (FlushFn)GetProcAddress(ux, MAKEINTRESOURCEA(136));
    if (setMode) setMode(dark ? 2 /*ForceDark*/ : 3 /*ForceLight*/);
    if (allow && wnd) allow(wnd, dark);
    if (flush) flush();
}

void SetMenuTestChoice(const std::wstring& text) {
    g_testChoice = text;
    g_testArmed = true;
}

std::wstring LastMenuItemsForTest() { return g_lastItems; }
void SetMenuTestMode(bool on) { g_testMode = on; }

} // namespace glimpse
