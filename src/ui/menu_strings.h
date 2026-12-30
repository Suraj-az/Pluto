#pragma once
#include "strings.h"
#include <windows.h>

namespace glimpse::msg {
// Carry a bounded catalog index in the item itself. No borrowed pointers.
// The English command name remains stable for scripted actions and glyphs.
constexpr ULONG_PTR kFirst = 0x504c0000;
inline void Tag(HMENU menu, UINT command, Id key) {
    MENUITEMINFOW item{sizeof item};
    item.fMask = MIIM_DATA;
    item.dwItemData = kFirst + unsigned(key);
    SetMenuItemInfoW(menu, command, FALSE, &item);
}
inline const wchar_t* Command(ULONG_PTR data) {
    return data >= kFirst && data < kFirst + unsigned(Id::Limit)
        ? English(Id(data-kFirst)) : nullptr;
}
inline void Append(HMENU menu, UINT command, Id key) {
    if (AppendMenuW(menu, MF_STRING, command, Get(key))) Tag(menu, command, key);
}
}
