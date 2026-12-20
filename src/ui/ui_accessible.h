#pragma once
#include <windows.h>

namespace glimpse::ui {
// label must have static lifetime. Parent lays out, paints, and handles BN_CLICKED.
enum class AccessibleRole { Button, Toggle, Percent };
HWND CreateAccessibleButton(HWND parent, const wchar_t* label, int id, AccessibleRole role = AccessibleRole::Button);
// Percent controls report 0..100. A range change posts WM_COMMAND with the new percentage + 1 in HIWORD.
void SetAccessibleValue(HWND control, int value);
}
