// Pluto - the one list of settings a person chooses. Settings > General > Export settings writes exactly these; setup and
// other tools that move settings use the same list. A new setting belongs in Prefs(), or in PrefsLeftOut() with the reason:
// src/core/tools/test_prefs.py fails for a key that is in neither. Shortcuts (key.*) have their own export (core/keymap.h).
#pragma once
#include <string>
#include <vector>

namespace glimpse {

inline constexpr int kPrefsFormat = 1;   // raise only when an existing key changes its meaning; new keys don't need it

struct Pref {
    enum Kind { Bool, Number, Choice, Color, List };
    std::wstring key;       // as in pluto.ini
    Kind kind;
    std::wstring def;       // what Pluto does when the key is missing
    std::wstring values;    // Choice: allowed words, separated by spaces. Number: "low high"
    const wchar_t* page;    // the heading in the exported file
};
const std::vector<Pref>& Prefs();

struct LeftOut { const wchar_t* key; const wchar_t* why; };
const std::vector<LeftOut>& PrefsLeftOut();

// The value in force now, also when it was never set; a damaged entry in pluto.ini reads as the default.
std::wstring PrefValue(const Pref& p);

std::wstring PrefsText();
// Complete or not at all: an existing file stays as it was when anything fails.
bool ExportPrefs(const std::wstring& path, std::wstring& err);

} // namespace glimpse
