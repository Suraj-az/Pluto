// Pluto - named keyboard shortcuts. Owned by core.
//
// Every shortcut in the app is a named action with default key combos. The user can rebind any of
// them in Settings > Shortcuts, stored in pluto.ini as  key.<action>=Ctrl+Shift+C / F11
// (several combos separated by " / ", "none" = unbound, missing/empty = defaults).
//
// Host actions (close, next, fullscreen, ...) are dispatched by the host. Previewer and editor
// actions are checked by their owners with keys::Is():
//     if (keys::Is(L"media.play_pause", vk, ctrl, shift)) { TogglePause(); return true; }
// Settings and the Guide list Actions() grouped by area and show Text(id) - always the live binding.
#pragma once
#include <windows.h>
#include <string>
#include <vector>

namespace glimpse::keys {

struct Combo {
    UINT vk = 0;
    bool ctrl = false, shift = false, alt = false;
    bool operator==(const Combo& o) const { return vk == o.vk && ctrl == o.ctrl && shift == o.shift && alt == o.alt; }
    bool Empty() const { return vk == 0; }
};

struct Action {
    const wchar_t* id;        // "close", "media.play_pause"
    const wchar_t* area;      // "General", "Navigation", "View", "Video & audio", "Images", "Documents", "3D", "Editor", ...
    const wchar_t* label;     // "Close the preview"
    const wchar_t* defaults;  // canonical combos, " / " separated: "Space / Esc"
    bool fallback = false;    // only fires when the previewer didn't use the key (copy_file = Ctrl+C)
    bool shadows = false;     // while its previewer is shown it wins over General keys (Space plays a video instead of
                              // closing); never reported as a conflict with them
};

const std::vector<Action>& Actions();
const Action* Find(const std::wstring& id);
std::vector<std::wstring> Areas();                  // in display order

std::vector<Combo> Get(const std::wstring& id);       // current bindings (ini override or defaults)
std::vector<Combo> Defaults(const std::wstring& id);
// Isolated process only, before any readers start. No access to the user's INI.
void SetIsolatedEditKeys(const std::wstring& value);
bool IsDefault(const std::wstring& id);
void Set(const std::wstring& id, const std::vector<Combo>& combos);   // writes the ini; empty list = "none"
void Reset(const std::wstring& id);                   // back to defaults
void ResetAll();

// Key-down test. Alt is read from the keyboard state. Numpad digits/+/- count as the main-row keys,
// and Shift is ignored for +/- when the binding has no Shift (Shift+= is how many layouts type +).
bool Is(const wchar_t* id, UINT vk, bool ctrl, bool shift);
bool Is(const wchar_t* id, const Combo& pressed);
Combo Pressed(UINT vk, bool ctrl, bool shift);        // + current Alt state
bool Match(const Combo& binding, const Combo& pressed);

// The resident UI thread owns these Windows shortcuts. Only three-modifier
// combinations go global, so a saved single key stays local to the preview.
void SyncConfettiHotkeys(HWND owner);
void ClearConfettiHotkeys(HWND owner);
bool ConfettiRegistered(const Combo& binding);
bool IsConfettiHotkey(WPARAM id, LPARAM key);

// Text
std::wstring Text(const Combo& c);                    // display: "Ctrl+Shift+C", "Ctrl+,", "Space"
std::wstring Text(const std::wstring& id);            // all bindings, display: "Space / Esc"; "" when unbound
// Explain contextual priority consistently in Shortcuts and the Guide.
const wchar_t* Context(const std::wstring& id);
std::wstring First(const std::wstring& id);           // first binding, display (menu hints)
std::wstring Canonical(const Combo& c);               // ini form: "Ctrl+Comma"
bool Parse(const std::wstring& text, Combo& out);     // accepts canonical and display forms
std::vector<Combo> ParseList(const std::wstring& text);
std::wstring KeyName(UINT vk);                        // display name of a bare key ("" for modifier keys)
bool IsModifierKey(UINT vk);

// ---- Backup: export / import of all bindings (Settings > Shortcuts) and undo of an import.
// Text format = pluto.ini lines (`key.<id>=Ctrl+Shift+C / F11`, "none" = unbound) with # comments; import also reads
// pluto.ini itself (other keys / [sections] are ignored) and JSON {"id": "binding"}.
struct ImportResult {
    bool ok = false;               // file could be read
    int imported = 0;              // recognised and valid (changed or not)
    int unknown = 0;               // ids that don't exist in this version (left alone)
    int invalid = 0;               // key syntax that couldn't be parsed (left alone)
    int conflicts = 0;             // imported bindings that share a combo with another action (kept as imported)
    std::wstring error;
    std::wstring Summary() const;  // "Imported 34 shortcuts, 2 not recognised, 1 conflict kept"
};
using Snapshot = std::vector<std::pair<std::wstring, std::wstring>>;   // action id -> raw ini value ("" = default)
Snapshot TakeSnapshot();
void RestoreSnapshot(const Snapshot& s);
std::wstring ExportText();                                  // the complete backup file (every action)
bool ExportToFile(const std::wstring& path, std::wstring& err);
ImportResult ImportText(const std::wstring& text);          // applies immediately
ImportResult ImportFromFile(const std::wstring& path);

// Other actions that would also fire on this combo (same area, or a global area). Used by the
// Settings capture dialog to warn before rebinding.
std::vector<std::wstring> Conflicts(const std::wstring& id, const Combo& c);

// The key message being handled is an auto-repeat (set by the preview window and the editors around OnKey).
inline bool g_repeat = false;
inline bool IsRepeat() { return g_repeat; }
// One of the action's keys is held down right now (K + L = step).
bool Held(const wchar_t* id);

} // namespace glimpse::keys
