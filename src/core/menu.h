// Pluto - popup menus: every right-click menu and drop-down of the app, drawn by ui/popup_menu in the app's own look.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <memory>
#include <string>
#include <vector>
#include "core/keymap.h"

namespace glimpse {
namespace msg { enum class Id : unsigned; }

// Command ids: previewers use 1..9999, the host uses kMenuHostBase and up.
constexpr UINT kMenuHostBase = 10000;

class Menu {
public:
    Menu();
    ~Menu();
    Menu(const Menu&) = delete;
    Menu& operator=(const Menu&) = delete;

    // Claim all live alternatives of a higher-priority action, including the
    // ones that do not fit beside its label. Lower-priority rows show the first
    // remaining binding, or none. This never changes the user's shortcuts.
    void ReserveKey(keys::Combo key) { taken_.push_back(key); }
    std::wstring Shortcut(const wchar_t* action, bool available = true) {
        if (!available) return {};
        std::wstring first;
        for (auto c : keys::Get(action)) {
            bool used = false;
            for (auto prior : taken_) if (keys::Match(prior, c)) { used = true; break; }
            if (!used && first.empty()) first = keys::Text(c);
            ReserveKey(c);
        }
        return first;
    }

    // accel is shown right-aligned ("Ctrl+C"); it's only a hint, keys are handled by OnKey.
    void Add(UINT id, const std::wstring& text, const wchar_t* accel = nullptr, bool enabled = true, bool checked = false);
    // accel from the keymap: menu.Add(id, L"Copy", keys::First(L"doc.copy"))
    void Add(UINT id, const std::wstring& text, const std::wstring& accel, bool enabled = true, bool checked = false) {
        Add(id, text, accel.c_str(), enabled, checked);
    }
    void Add(UINT id, msg::Id key, const std::wstring& accel = {}, bool enabled = true, bool checked = false);
    void Add(UINT id, msg::Id key, std::nullptr_t, bool enabled = true, bool checked = false) {
        Add(id, key, std::wstring{}, enabled, checked);
    }
    void Radio(UINT id, const std::wstring& text, bool selected, bool enabled = true);
    void Separator();
    Menu& Sub(const std::wstring& text, bool enabled = true);   // submenu, owned by this menu
    bool Empty() const;

    // Shows the menu at a screen point and returns the chosen id (0 = dismissed).
    // In script/test mode (SetMenuTestChoice) it doesn't show anything and returns the matching id.
    UINT Show(HWND owner, POINT screenPt);
    // Drop-down of a control (its screen rectangle), at least as wide.
    // over: the control shows the current choice, and the list opens over it (combo boxes). false: under or above a button.
    UINT ShowDropDown(HWND owner, const RECT& control, bool over = true);
    HMENU Handle() const { return h_; }

private:
    UINT Run(HWND owner, POINT pt, const RECT* dropFrom, bool over = false);
    std::vector<keys::Combo> taken_;
    HMENU h_;
    std::vector<std::unique_ptr<Menu>> subs_;
    bool lastWasSeparator_ = true;
};

// Call once at startup and whenever the theme changes: makes popup menus follow dark/light.
void SetMenuDarkMode(bool dark, HWND anyWindowOfOurs);

// Test hook (used by --script "menu:<text>"): the next Menu::Show picks the first item whose text
// (without '&' and accelerator) equals text, case-insensitive, searching submenus too.
// Also records the item texts of that menu for the script log.
void SetMenuTestChoice(const std::wstring& text);
std::wstring LastMenuItemsForTest();   // "Copy|Select all|Find...|..." of the last menu shown/scripted
void SetMenuTestSnapshot(const std::wstring& png);   // the next menu is drawn into this PNG instead of shown
void SetMenuTestMode(bool on);          // --snap/--bench: never show a real menu (dismiss unless scripted)

} // namespace glimpse
